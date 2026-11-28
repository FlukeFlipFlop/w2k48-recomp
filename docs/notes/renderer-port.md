# Renderer port

Reference for the port of Vita3K's GXM renderer (DECISIONS.md D12): what it is, how to build and
run it, how the capture, replay and live paths work, and which instruments exist. It describes
the port as it stands; how it got here is in the private investigation logs.

## Layout

| Path | What |
|---|---|
| `src/renderer/CMakeLists.txt` | The port's own build |
| `src/renderer/include/port/renderer_port.h`, `src/renderer/src/port_state.cpp` | The port's environment: flat guest region, renderer state, window, frame host; `create_session` / `destroy_session` |
| `src/renderer/include/port/capture.h`, `src/renderer/src/capture.cpp` | The capture format (authoritative for kinds and aux layouts), reader and writer |
| `src/renderer/include/port/commands.h`, `src/renderer/src/port_commands.cpp` | The command executor shared by replay and the live sink |
| `src/renderer/include/port/live.h`, `src/renderer/src/port_live.cpp` | The live sink's C API, called from the runtime |
| `port/measure.*` | Image and swapchain readback (`measure_image`, `current_colour_image`, `measure_vk_image`, `measure_swapchain`) |
| `src/renderer/src/shim_emulator.cpp` | Link-level stubs for the emulator-only symbols the renderer references |
| `src/renderer/src/replay_main.cpp` | The `replay` tool: argument parsing and measurement around the shared executor |
| `src/renderer/tools/compare_frames.py`, `compare_digests.py` | Image and digest comparison (see "Instruments") |
| `src/renderer/patches/vita3k-recorder.patch` | Everything the port needs from the Vita3K tree: the recorder, the A/B instruments, the shader-cache key fix. Reproduces the tree from a pristine `HEAD`, file for file |
| `src/renderer/patches/vita3k-shader-cache-key.patch` | The shader-cache key fix alone, in upstream shape (4 files, no instrumentation) |
| `src/renderer/patches/vita3k-border-address-mode.patch` | `translate_address_mode`: `*_IGNORE_BORDER` mapped to the results the SDK says they have (repeat / clamp-to-edge) and the misleading "unhandled border color" error removed; one file, in upstream shape |
| `src/renderer/patches/vita3k-libc-rand.patch` | `SceLibc`'s `rand`/`srand` on the console's own generator (`libc.elf`'s 64-bit LCG) with `W2048_RAND_SEED`/`W2048_TRACE_RAND`, plus `load_self.cpp`'s opt-in routing of those two NIDs to the HLE export, so the emulator and the runtime draw the same stream (DECISIONS D63, docs/notes/deterministic-mode.md); two files |
| `src/renderer/probe.sh` | Syntax-probe one Vita3K translation unit against the port's flags |
| `src/runtime/gxm.c`, `gxm_capture.c`, `gxm_live.c` | Runtime side: the GXM HLE that emits commands, the capture writer that is also the live seam, the live glue (no-ops when `LIVE=0`) |

## Build

```sh
# the prebuilt third-party libraries come from Vita3K's own Release build (LLVM bitcode)
cmake --build Vita3K/build/linux-ninja-clang --config Release -j2

# the port and the replay tool
cmake -S src/renderer -B build/renderer -G Ninja
cmake --build build/renderer -j2

# the runtime with the live renderer linked in
make LIVE=1
```

- **`make LIVE=1` alone does not rebuild the port.** It relinks the binary against
  `build/renderer/librenderer_port.a`; an edit to `src/renderer/src/*` needs
  `cmake --build build/renderer` first, or the "new" binary is the old port with a fresh
  timestamp. Check the library's mtime, not the binary's.
- **clang++, not g++**: the Vita3K tree is C++23 and uses `std::ranges::to`, which GCC 13's libstdc++
  lacks.
- **The link needs `-flto`**: Vita3K's Release build compiles `external/*` to LLVM bitcode, so GNU ld
  cannot read `libSDL3.a` and friends.
- The port finds the prebuilt externals in `Vita3K/build/linux-ninja-clang`; `-DVITA3K_DIR=` and
  `-DVITA3K_LIBS=` point elsewhere. Include set and defines come from Vita3K's own
  `compile_commands.json`, so the port compiles against the same headers as the emulator.
- The Vita3K tree must carry `vita3k-recorder.patch` (`cd third_party/Vita3K && patch -p1 < ../../src/renderer/patches/vita3k-recorder.patch`).
  The instruments in it are environment-guarded and inert in normal runs.
- `make LIVE=1` compiles the runtime's C sources with `cc` and links with `clang++ -flto` (compiling
  them as C++ breaks `_Static_assert` and `void *` conversions). It also needs `libswscale` and
  `libavutil`. Objects live in `build/runtime-$(LIVE)`, so switching flavour relinks. `LIVE=0`
  is the plain C build with no Vulkan.
- **The two flavours have separate binaries**: `build/w2048-recomp` (plain) and
  `build/w2048-recomp-live` (`LIVE=1`). They shared one path until 2026-10-19, and a plain
  `make` run in another window relinked over the executable a live run was 25 minutes into - the
  run keeps executing the old inode, but the next launch silently picks up the other flavour.

## What the port compiles and stubs

63 translation units in `librenderer_port.a`: Vita3K's renderer from its own sources (41 files,
OpenGL backend included so the library is self-contained) plus the support modules it links
against (`mem`, `vkutil`, `glutil`, `gxm` format helpers, `util`, the generated `version.cpp`).
Nothing is copied or forked.

`shim_emulator.cpp` satisfies the emulator-side symbols with about 83 small definitions, so a
signature can never silently differ from the emulator's: the overlay system (`overlay::*`, reached
only through `State::overlay_manager`, which the port leaves null) and the font statics. The
GXP->SPIR-V translator is linked for real (R2, docs/notes/r2-shaders.md). System libraries: Boost
filesystem, FFmpeg (`libswscale`/`libavutil`), OpenSSL, Vulkan, `dl`, `m`, `pthread`.

Vita3K's `SceGxm.cpp` is **not** ported: it is written against the emulator's kernel, threads and
`EmuEnvState`. The runtime's `gxm.c` emits the same `renderer::Command` stream instead, which is the
seam everything below is built on.

## The Vita3K patch files

Every change to the vendored `Vita3K/` tree is carried as a patch in `src/renderer/`, and each one
is validated with `git -C Vita3K apply --check --cached <patch>` (GUARDRAILS 69). What each is for:

| Patch | Touches | What it does | Where it is explained |
|---|---|---|---|
| `vita3k-recorder.patch` | `port_trace.h`, `batch.cpp`, `shaders.cpp`, gl+vulkan, `surface_cache`, `texture` | The capture recorder: `W2048_CAPTURE`, typed records, the surface-cache invariants | "The capture format", "Producers" |
| `vita3k-shader-cache-key.patch` | `shaders.cpp`, `compile_program.cpp`, `pipeline_cache.cpp` | Keys a cache entry by its translation inputs, not the program hash alone | docs/notes/r2-shaders.md, GUARDRAILS 7 |
| `vita3k-zero-drain-no-wait.patch` | `batch.cpp`, `threads/queue.h` | A zero-drain queue does not wait out `max_wait_ms` - the sink submits from the guest's own thread | "The live sink", GUARDRAILS 32 |
| `vita3k-calltrace.patch` | `modules/module_parent.cpp` | `W2048_TRACE_IMPORT_CALLS` on the emulator's import path (the B2 differential) | Phase B in docs/notes/recompiler-runtime.md |
| `vita3k-libc-rand.patch` | `SceLibc.cpp`, `load_self.cpp` | The console's own MMIX LCG for `srand`/`rand`, and leaving `libc.suprx`'s exports unregistered so the eboot's stubs take the HLE path | docs/notes/deterministic-mode.md, DECISIONS D63 |
| `vita3k-unnormalized-texture.patch` | `vulkan/texture.cpp` | `unnormalizedCoordinates = VK_TRUE` for a sampler whose texture asks for it | DECISIONS D55 |
| `vita3k-border-address-mode.patch` | `vulkan/gxm_to_vulkan.cpp` | The sampler's border address mode for unnormalized coordinates | DECISIONS D55 |
| `vita3k-staging-buffer-growth.patch` | `vulkan/texture.cpp` | Grows the texture staging buffer for an upload larger than it, and digests the guest source bytes at bind time | not described anywhere yet |
| `vita3k-pvrtc-linear-stride.patch` | `pvrt-dec.cpp`, `format.cpp`, `functions.h`, `pvrt-dec.h` | A `block_linear` decode for linear-stride PVRTC textures | not described anywhere yet |
| `vita3k-pvrtc-parallel.patch` | `pvrt-dec.cpp` | PVRTC decoder speed: persistent worker pool for textures of 64 K pixels or more, a direct 4bpp block decoder (`pvrtcDecodeBlock4`, `target_clones` avx2/sse4.1), twiddle tables, division-free word wrap. Byte-identical to the original (`W2048_PVRT_GENERIC=1` selects the original block code, `W2048_PVRT_THREADS=1` one thread). Applies on top of `vita3k-pvrtc-linear-stride.patch` | performance.md "PVRTC decode off the slow frames" |
| `vita3k-texture-cache-size.patch` | `texture_cache.h` | `TextureCacheSize` 1024 -> 4096 so the race's textures are not evicted and re-decoded (applied to the tree 2026-11-06; it had not been) | performance.md "PVRTC decode off the slow frames" |
| `vita3k-texture-upload-trace.patch` | `texture/cache.cpp` | `W2048_TRACE_TEXUPLOAD=1` (one line per upload: first / evicted / dirty_same / changed, ms) and `W2048_PVRT_DUMP_DIR` (save PVRTC sources for the decoder differential) | same |
| `vita3k-null-index-buffer.patch` | `vulkan/scene.cpp` | Refuses a draw with a zero index pointer or count in `draw()`; a second layer, the runtime refuses that case first (ANOM-047). Regenerated 2026-11-06 as a valid patch; the tree carries it | ANOM-047 |
| `vita3k-uniform-snapshot.patch` | `commands.h`, `state_set.cpp`, `vulkan/functions.h`, `vulkan/scene.cpp` | `Command::FLAG_HOST_SNAPSHOT` (flags bit 2) + a host pointer at command data +15: `set_uniform_buffer` copies the guest-bound block into the double-buffer mirror (or ring buffer) from the snapshot instead of reading guest memory. The port sets it for live records (`W2048_UNIFORM_SNAPSHOT=0` = old path) | async submit design, task 18 step 1 |
| `vita3k-texture-protect-order.patch` | `texture/cache.cpp`, `texture_cache.h`, `vulkan/types.h` | protect the texture pages before reading them; `TextureCacheInfo::dirty` and `TrappedBuffer::dirty` are `std::atomic<bool>`; `W2048_TEXTURE_CACHE_SIZE=<8..4096>` shrinks the cache for eviction tests | task 18 step 2 |
| `vita3k-texture-edge-pages.patch` | `texture/cache.cpp`, `texture_cache.h` | a texture on the protect path (>= 4 host pages, `use_protect`) keeps `TextureCacheInfo::edge_hash`, a hash of its own bytes in the unprotected partial head/tail pages (`hash_texture_edges`); `upload = dirty \|\| edge hash changed`, stored at upload. Upstream candidate `<scratch>/vita3k-upstream-prs/7-texture-edge-pages.patch` | ANOM-089 (the Zone-race lighting ring, three 256x32 slots rewritten in a head page, was uploaded once and never again), task 84 |
| `vita3k-surface-dirty-atomic.patch` | `vulkan/surface_cache.h`, `vulkan/surface_cache.cpp` | `ColorSurfaceCacheInfo::dirty` and `need_surface_sync` are `shared_ptr<std::atomic<bool>>` (the page-fault callback writes them on the guest thread, the submit thread reads them); the dirty flag is cleared before the surface is re-protected, not after. Surface sync is ON in live (see "Async submit thread") | task 18 step 4 |
| `vita3k-buffer-coherence.patch` | `vulkan/renderer.cpp` | The `r_stale_buf` buffer coherence check (log only) | "Memory lifetime trace and the buffer coherence check" |
| `vita3k-shader-cache-key.patch` (pipeline part) | see row above | The `pipeline_cache` half: pipeline recipes (`PipelineRecipe`, `read/save_pipeline_recipes`), `W2048_FORCE_RECOMPILE_SHADERS`, render-pass keys. The `shaders`/`compile_program` half is carried by `vita3k-recorder.patch` | ANOM-061 |
| `vita3k-async-cache-save.patch` | `vulkan/pipeline_cache.h`, `.cpp` | Pipeline-cache save moved off the render path; `drain_async_compilations` | task 18 |
| `vita3k-texture-lifetime-hazards.patch` | `vulkan/texture.cpp`, `vulkan/scene.cpp` | Deferred destroy of evicted images and replaced samplers, `[texture-hazard]`/`[sampler-hazard]` logs, a draw skips a descriptor whose view is null | ANOM-061 (placed by content) |
| `vita3k-vertex-stream-size.patch` | `vulkan/scene.cpp` | Vertex stream sizes are computed for every mapping method; `max_index` from the index data on the ring-buffer path | DECISIONS D37 (with mapping off nothing drew); ANOM-061 |
| `vita3k-vulkan-hang-diagnostics.patch` | `vulkan/context.cpp`, `screen_renderer.cpp`, `texture.cpp` | Opt-in (default = stock, waits forever): `W2048_V3K_FENCE_TIMEOUT_MS=<n>` (`=1` is 3000) bounds the fence/condvar waits and logs `[vulkan-hang]` plus the fence status on a timeout (task 55) | ANOM-061 (placed by content) |
| `vita3k-visibility-trace.patch` | `vulkan/context.cpp` | Opt-in `W2048_TRACE_VIS=1`: one `vis-resolve: scene queries groups gpu_buffer_null mapping first_buf` line per `resolve_visibility_queries`, one `vis-sync: addr gpu_value` line per 4-byte visibility word copied back to guest memory by the wait thread (task-87) | ANOM-090 |
| `vita3k-shaderlog-optin.patch` | `renderer/src/shaders.cpp` | The `cache/shaderlog/` dump (`.gxp` plus the USSE `.dsm`/debug text, ~150 MB after a long session) is OFF by default; `W2048_TRACE_SHADERLOG=1` turns it on. The `.spv` entries in `cache/shaders/` are unaffected. (Vita3K's `log_active_shaders` does not gate it: it controls draw logging.) | task pub-10 |
| `vita3k-a12-timing.patch` | `display/display.cpp`, `vulkan/screen_renderer.cpp` | A12 experiment, both opt-in (default = stock): `VITA3K_A12_HZ` sets the emulated display rate; `W2048_V3K_IMMEDIATE_PRESENT=1` forces the Immediate present mode instead of the stock mailbox > fifo-relaxed > fifo preference (task 55) | docs/notes/a12-timing.md |
| `vita3k-auto-press.patch` | `ctrl/ctrl.cpp` | `W2048_AUTO_PRESS=<button>:<first>:<last>[,<period>]` presses a pad button in a vblank window (skips the boot movie) | docs/notes/vita3k-automation.md |
| `vita3k-capture-trigger.patch` | `batch.cpp`, `port_trace.h`, `io/io.cpp` | `W2048_CAPTURE_ON_RACE` two-stage trigger, `W2048_DIGEST_FOLLOW_CAPTURE`, capture page budget 131072 | "The capture format" |
| `vita3k-texture-eviction-bound.patch` | `texture/cache.cpp`, `texture_cache.h`, `vulkan/types.h`, `vulkan/texture.cpp`, `util/containers.h`, `vulkan/surface_cache.h` | Cache eviction skips textures and samplers bound in the active draw state (`get_lru_matching`, `is_texture_bound`); `last_frame_rendered` zero-initialised | GUARDRAILS, "Cache eviction must skip" |
| `vita3k-vulkan-renderer-init.patch` | `vulkan/renderer.cpp` | `textureCompressionBC` enabled, `texture_cache.init(false, ...)`, `enable_memory_mapping` guards in two functions | BC: the font is BC2, and the guards make mapping a no-op under NOMAP (both DECISIONS D37). `init(false)`: purpose unrecorded; the port overrides it (`use_protect = true` in port_state.cpp), so it affects standalone Vita3K only (hashing instead of page protection). Task-54 |
| `vita3k-build-clang-expected.patch` | `CMakeLists.txt`, `cmake/qt6.cmake` | Defines `__cpp_lib_expected` for Clang on a libstdc++ without it | host build |
| `vita3k-adhoc-reuseaddr.patch` | `net/src/p2psocket.cpp` | `SO_REUSEADDR` on every P2P socket before `bind`, so a recomp instance can share the folded port 7328 on the same host (docs/notes/multiplayer-adhoc.md, task-71) | task 71 |
| `vita3k-externals-only.patch` | `CMakeLists.txt` | `-DW2048_EXTERNALS_ONLY=ON` returns right after `add_subdirectory(external)`, so the externals can be configured and built without Qt6 or the emulator (project checkout, 2026-11-13) | project layout |

**Where the series lives (project checkout, 2026-11-13).** The patches are in `src/renderer/patches/`; `src/renderer/patches/series` lists them in apply order, each tagged `port` (applied by `tools/vita3k_prepare.sh` to the `third_party/Vita3K` submodule) or `reference` (calltrace, libc-rand, auto-press, adhoc-reuseaddr: only for the reference emulator, applied by hand to the workspace's `Vita3K/`). `vita3k-externals-only` is last.

**Migration to mainline (2026-11-13).** `third_party/Vita3K` moved from `53b9cdd2` to upstream `d83c0bf6` (157 commits). The series was imported as commits on the old pin, rebased with real 3-way merges, and regenerated with the same names, order and prose headers. Conflicts that needed a decision (the other patches applied without textual change):
- `recorder`: `pipeline_cache.cpp` keeps upstream's `masked_fetch_shaders` map and `manifest_lists` check but keys the shader map by `lookup_key` (program hash xor translation inputs) and drops upstream's disk precompile (`precompile_shader` returns nullptr: the on-disk cache is keyed by inputs, see `shader-cache-key`); `scene.cpp` keeps upstream's ordered-fetch draw and our trace blocks; `surface_cache.cpp` keeps upstream's `state.frame_timestamp` for `last_frame_rendered` (upstream now reads it against `state.frame_timestamp`; the old patch stored `port_trace::current_frame` there) and upstream's `queue_mutex` in the readback.
- `calltrace`: `call_import` returns `CallResult` now. `pvrtc-linear-stride`: `pCompressedData` is `const`. `unnormalized-texture`: `texture.true_lod_min()`. `staging-buffer-growth`: `frame_timestamp` is `state.frame_timestamp` (95f49e26). `hang-diagnostics`: the wait thread uses `device` and the frame-state condvar is `state.new_frame_*`. `shader-cache-key`, `async-cache-save`: `std::ifstream`/`std::ofstream` (upstream dropped `fs::ifstream`). `auto-press`: the function moved to the top of `ctrl.cpp` (upstream rewrote keyboard handling).
- Verified: the whole series (29 patches) applies to pristine `d83c0bf6` and the 25 `port` patches build with no C++23 shim (`make port`, clang + libstdc++ 14; the shim in workspace `<private>/tools/build_vita3k.sh` is for the full emulator). Nested submodules `external/ffmpeg` and `external/psvpfstools` moved with the pin. The framehash baseline moved (ANOM-086: a vblank offset at frame 11508 that is not explained; restoring the old `last_frame_rendered` units gave identical hashes, so that merge choice is not the cause). It was also expected to move for upstream pixel changes ( RGBA4444 surfaces, GXM mask buffer, U1U5U5U5, min-LOD, USSE exponentials, YUV422 `5482414e`, overlapping transfer copies); re-baseline per GUARDRAILS 85.
- The upstream-PR candidates cut from this series are in `<scratch>/vita3k-upstream-prs/` (workspace) and described in the maintainers' backport notes (not published).

**Apply order and checking (ANOM-061, verified 2026-11-09 in task 53).** The patches reproduce the live tree from pristine `HEAD` (`53b9cdd2` then; `d83c0bf6` since 2026-11-13, see above) when applied in
this order: `recorder`, `zero-drain-no-wait`, `calltrace`, `libc-rand`, `border-address-mode`, `pvrtc-linear-stride`, `pvrtc-parallel`, `texture-cache-size`,
`texture-upload-trace`, `uniform-snapshot`, `texture-protect-order`, `texture-edge-pages`, `surface-dirty-atomic`, `buffer-coherence`, `shader-cache-key`, `unnormalized-texture`,
`staging-buffer-growth`, `null-index-buffer`, `async-cache-save`, `texture-lifetime-hazards`, `vertex-stream-size`, `vulkan-hang-diagnostics`, `a12-timing`,
`auto-press`, `vulkan-renderer-init`, `build-clang-expected`, `capture-trigger`, `texture-eviction-bound`, `adhoc-reuseaddr` (task 71: 28 patches, 36 files, sha256-identical to the live tree; the table above is in a different, thematic order). In a
scratch clone `git apply --check` then `git apply` of all 27 in that order gave a tree whose 35 changed files are byte-identical to the live tree (sha256, same
file set), and reverse-applying them in reverse order from the live file state returned pristine `HEAD`. A patch cannot be checked alone against pristine `HEAD`
(`--cached`) or reverse-checked alone on the live tree where a later patch touches the same lines; check the whole chain in a scratch clone
(private notes). Several patches carried overlapping hunks before (the old `shader-cache-key`, `unnormalized-texture`,
`staging-buffer-growth` held copies of recorder hunks); each hunk now lives in exactly one patch.

## Memory model

The port uses Vita3K's own `MemState` (`mem::init`): a 4 GiB mapping where guest address equals byte
offset, the same shape the runtime uses. `Ptr<T>::get(mem)` and every guest read in the renderer
therefore mean what they mean in the emulator.

- **Replay**: the capture's ranges are reserved exactly in Vita3K's allocator (`GuestMemory::load`),
  because the surface cache protects the pages it renders into and the access-violation handler only
  unprotects pages the allocator knows.
- **Live**: the session is created before the runtime maps anything, and the runtime loads the guest
  at `port::GuestMemory::base()` (`0x400000000`), so the guest's writes and the renderer's reads are
  the same memory. `Resources::trust_guest_memory` is set, because the runtime owns the whole region
  and the port's page allocator knows nothing about its heap.
- **Live runs use the default double-buffer mapping.** The device loss that once pushed live runs to
  `W2048_PORT_NOMAP=1` (ANOM-007, archived as moot 2026-11-09) does not occur: a 150,000-frame default
  run (<scratch>/long-run/20261108T094723Z, log line "Using the following memory mapping method: Double
  buffer") had no device loss. `W2048_PORT_NOMAP=1` remains an option; with it live digests carry no
  payload hashes (ANOM-101) and a draw that samples a render target as a texture reads guest memory
  the renderer never wrote back.

## Session setup rules

Each of these cost a crash or a hang; `create_session` and `destroy_session` implement them.

1. Call `renderer->late_init(config, game_id, mem)` after `renderer::init`; it builds the pipeline
   and texture caches.
2. Call `renderer::set_app("PCSA00015", "eboot")`; it sets the shader cache path.
3. Apply the renderer config the emulator applies in `apply_renderer_config`, above all
   `res_multiplier`: zero makes every render target zero-sized.
4. Leave `memory_mapping` at its default for replay; `"disabled"` has no case in
   `VKState::map_memory` and maps nothing.
5. Set `should_display = false` and `context = nullptr`. They have no initialiser, and the port has no
   render thread to clear them; a non-zero `should_display` makes `process_batches` skip every
   command.
6. Shut down in the emulator's order: abort the request queue (the GPU wait thread only returns
   then), `cleanup()`, destroy the renderer, then the frame host's `destroy_render_context()`.

### What a capture cannot tell you

Guest memory in a capture is a **snapshot** taken when the recorder flushed - no guest code runs during
a replay, so every page stays as captured. Measuring a sampled texture's bytes therefore answers "what
did this surface hold when the capture was written", not "what did this draw read". On the frame-600
capture every render-target surface is uniformly zero *in the snapshot* (the frame's clears have run)
while the port's own images show the draws producing nothing either - the two statements are about
different moments and only the second is about rendering.

The instrument is still worth having (`--inspect-draws` reports each sampled texture as "N distinct
byte values, most common in X %"): a texture that is uniform *in the snapshot* and one that holds an
atlas are told apart at a glance, and that is how the 32x32 atlas was distinguished from the render
targets. It just cannot substitute for measuring the port's target after each draw, which is what the
`draw result:` line does.

### The emulator's own capture is a working oracle

Vita3K is built here with the recorder, so it writes captures in the same format
(`W2048_CAPTURE`/`_START`/`_FRAMES`/`_SECONDS`, verified present in the binary). Replaying one through
the port answers "can the port draw this game at all" in a minute, without running our runtime:

```sh
DISPLAY=:1 W2048_CAPTURE=/tmp/v3k.capture W2048_CAPTURE_START=<frame> W2048_CAPTURE_FRAMES=2 \
  timeout 130 Vita3K/build/linux-ninja-clang/bin/Release/Vita3K -r PCSA00015 --frontend sdl -l 3
./build/renderer/replay --assets Vita3K/build/linux-ninja-clang/bin/Release \
  --capture /tmp/v3k.capture --dump-frame /tmp/v3k.ppm
```

The first one tried (frame 600 of the emulator's run) is the opening video - a leaf on wet asphalt -
and the port renders it correctly (mean 147/134/113, max 255). That is the control this project
should have used from the start: **a picture that is wrong on our side, right on theirs, is a
difference in the stream our runtime produces**, and the port is exonerated in one minute.

What it showed immediately, comparing the two streams' full-screen quads: the emulator composites by
sampling the **960x544 RGBA16F offscreen surface** as a texture; our runtime's equivalent quad samples a
**32x32** atlas. The composite draw that carries the picture is missing or mis-bound in the stream our
runtime produces (ANOM-018).

**A capture is a snapshot of the pages, not a list of addresses (2026-10-27).** `finish()` used to
write `mem.memory.get() + page` for every page it had validated when the command was recorded; on the
attract race one of those pages was gone by flush time, and the write faulted inside `fwrite`
(`mem base + guest 0x77e00000`, reported as "Unhandled access to 0x477e00000"). The recorder now keeps
the 4 KiB bytes, copied when the page is first looked at - 10 frames of the race is 217 MB and 55,249
commands. The page sizes of the guest's own GPU pools are the same in both builds (`0x60000000` +96 MB
and `0x70000000` +111 MB in the emulator, `0x92000000`/`0x98000000` here), so only the base differs.

The runtime's writer (`src/runtime/gxm_capture.c`) had the same shape and now does the same: it
kept page addresses and read them in `finish()`. Here the memory cannot vanish, but with
`W2048_CAPTURE_FRAMES > 1` the later frames overwrite it, so an earlier frame's commands replayed
against later bytes - the two writers would then disagree about what a capture *is*, which D62's
field-by-field diff depends on. `src/runtime/tests/test_gxm_capture.c` pins it: record a page,
overwrite it, flush, and the file must still carry the first pattern.

Frame *numbers* are not comparable across the two builds (the emulator was in the video at frame 600
where ours is still on a logo), so an aligned comparison needs the guest's own progress marker.

### Bisecting a capture (private tooling)

The replay tool's `--skip` names *opcodes*, so it cannot answer "is command 232 the problem or is it
the three commands before it". a private tool cuts a capture instead: to a prefix of commands (stop after index N), or with chosen command indices removed (drop A,B,C), or it lists the commands.

`--list` prints each command's index, opcode, kind and payload words, which is how the recipe behind
a stall gets named. It found the one behind ANOM-017 in five runs of about a minute each.

### Timing a replay ("slow" or "stuck"?)

`W2048_REPLAY_TIMING=1` prints, per opcode, how many commands ran and the mean milliseconds for each,
and a line per command that took 200 ms or more with the loop's elapsed time. It is what tells a run
that is *slow* (growing means) from one that will never finish. The queue-depth line that named
ANOM-017 was removed once it had done its job; the guard that reports a full queue - by command index,
with a non-zero exit - stays, because that failure mode returns silently otherwise.

`W2048_TRACE_LOOP=1` is the complement: it prints `loop: <index> op <n> submit` and `... done` around
each submission, so the last `submit` without a `done` is the command that never returned.

### Running the replay tool without guessing

The replay tool's stdout is block-buffered, so a stall is indistinguishable from slow work: start it
under `stdbuf -o0` and it prints each phase as it happens (`loaded 2988/2988 blocks`, `command
census: ...`, then `Generating vulkan spv shader ...`, then per-command lines under `--verbose`).
It exits on `SIGTERM` (installed in `main`, because the renderer's threads had made the process
survive it and `timeout` then left orphans behind for hours), but check `ps` for leftovers from a run
that was killed another way: two writers to one log file look exactly like one run repeating itself.

The tool is both the producer and the consumer of the renderer's command queue, and that queue holds
**30** lists (`maxPendingCount_`, set by the renderer's context creation). A list that never becomes
ready therefore fills it, and the next `submit_command_list` blocks inside `Queue::push` with nothing
able to drain it - a deadlock, not slowness (ANOM-017). Two guards are now
in place: the sync opcodes are skipped by default (`REPLAY_KEEP_SYNC_OPCODES=1` puts them back), and a
full queue is reported by command index and exits non-zero instead of hanging. A 674-command capture
plays in about a minute, and every command reports `status=32606` - the tool's own `kNoResult`
("handler reported nothing"), not `CommandErrorCodePending` (-1).

## The capture format

`include/port/capture.h` holds the layout:

```
"W204"  u32 version  u32 frame  u32 block_count  u32 command_count
blocks:    u32 guest_address; u32 size; u8 bytes[size]
commands:  u8 opcode; u8 flags; u8 kind; u8 reserved; u8 data[32]; u32 aux_size; u8 aux[aux_size]
```

A command is a `renderer::Command`: opcode, flags and a 32-byte payload. Most payloads hold guest
addresses, so payload plus the guest memory it points at is the command's whole state; the two host
pointers (`status`, `next`) are rebuilt by the reader. Versions 1-3 all read.

`kind` says which payload words are host pointers, and `aux` carries the data behind them:

| Kind | Command | Carries |
|---|---|---|
| 0 | any | nothing: raw, replayed verbatim |
| 1 | `CreateContext` | the slot to fill |
| 2 | `CreateRenderTarget` | the slot, and a copy of `SceGxmRenderTargetParams` (a stack temporary in the game) |
| 3 | `SetContext` | the render target by creation index, copies of the colour and depth-stencil surfaces |
| 4 | `SetScreenFilter` | the filter string |
| 5 | `NewFrame` | the display frame info and the context by index |
| 6 | `SetState(Program)`, vertex | the vertex program's `attributes` and `streams` |
| 7 | `SetState(Program)`, fragment | the pipeline's `VkPipelineColorBlendAttachmentState` plus a present flag, verbatim |
| 8 | `Draw` (`DrawStreams`, v3) | `u32 count` then `count x {u32 address; u32 size; u8 bytes[size]}`: the vertex streams at draw time |

Opcodes seen in this game's streams: 0 `CreateContext`, 1 `CreateRenderTarget`, 2 `MemoryMap`,
4 `Draw`, 9 `SetState`, 10 `SetContext`, 11 `SyncSurfaceData`, 13/14 the sync-object signal and wait,
16 `SetScreenFilter`, 17 `NewFrame`.

Pages dominate a capture's size and are deduplicated; a command costs about 40 bytes. The recorder
follows payload pointers one level, captures uniform blocks, texture data and draw-time streams
explicitly, and stores each page as it is at flush time (see "What a replay can validate").

## Producers

**The emulator** (`vita3k-recorder.patch`, in `renderer/src/batch.cpp`):

```sh
W2048_CAPTURE=$PWD/work/x.capture W2048_CAPTURE_START=180 W2048_CAPTURE_FRAMES=20 \
    Vita3K/build/linux-ninja-clang/bin/Release/Vita3K --frontend sdl -r PCSA00015 -l 1 -w
```

- `W2048_CAPTURE_START` records a later window and keeps the session setup and every resource
  creation from before it, so the window replays. A capture at frame 2740 is about 64 MB and takes
  one emulator run of about 100 s.
- `W2048_REF_PPM=<prefix>` with `W2048_REF_EVERY=<n>` writes the emulator's own images as
  `<prefix>.frame<F>.surf<addr>.ppm` when they have content; the last frame of a capture is always
  dumped, so it pairs with the frame a replay ends at. `-C` cannot serve: its Vulkan path returns
  before writing. Readback costs a `waitIdle` per image (about 60 fps down to 3 when every frame is
  sampled); `W2048_REF_EVERY=300` costs nothing measurable.
- A wall-clock deadline flushes the capture, because a new scene can spend minutes translating
  shaders with the renderer thread blocked.

**The runtime** (`src/runtime/gxm_capture.c`): writes the same v3 format with the same
`W2048_CAPTURE`, `W2048_CAPTURE_START` and `W2048_CAPTURE_FRAMES`. The frame boundary is the display
callback. Object ids are counted per capture, because a replay resolves them against the objects the
capture contains. `gxm.c` emits the commands Vita3K's SceGxm emits for the same exports;
`gxm_emit_active()` says whether a capture or a live renderer is consuming.

**Windows start mid-frame.** The first `NewFrame` a window sees closes a frame already running, so
the first frame holds the tail of one frame and the head of the next and is not comparable. Record
one frame more than needed and compare from the second.

## The replay tool

```sh
./build/renderer/replay --assets Vita3K/build/linux-ninja-clang/bin/Release \
    --capture <scratch>/x.capture [options]
```

| Option | Effect |
|---|---|
| `--assets <dir>` | Must be a Vita3K *bin* directory (the one containing `shaders-builtin`). Anything else dies with `Unhandled access to 0xF8` before printing; a check is still to be added |
| `--selftest <file>` | Write, read and replay a synthetic capture |
| `--verbose`, `--drain-ms`, `--window` | One line per command; drain timeout; show a window |
| `--until-frame N`, `--scan-frames [--scan-stride N]` | Stop at, or measure, frames of a stream |
| `--dump-frame <prefix>` | Write the frame's images as PPM, named like the emulator's |
| `--probe-clear` | Paint the target and read it back (proves the readback) |
| `--inspect-draws N --inspect-skip M` | Decode N draws after skipping M: state, layout, first vertices, uniforms |
| `REPLAY_SKIP_OPCODES=13,14` | Skip the sync commands; required for runtime captures (DECISIONS.md D20) |

Commands are submitted one per list and the renderer's queue is drained between them, so each binds
to what earlier commands created. Two replays of one capture produce byte-identical images. A
20-frame late window replays in about 60 s, most of it the first run's shader translation.

## The live sink

The seam is the capture writer: `gxm_capture_push_typed` is the one function every record passes
through, and in a live run it forwards each record to the renderer in the capture's own terms.
Both consumers call the same executor (`port/commands.h`): `Resources`, `bind_payload`, `state_id`,
`prepare_program_object`, `submit_record`, `flush_scene`, `present_frame`, `wait_until_complete`.

What a live run does differently from a replay:
- every address is live, so the capture-range check is a no-op, and `DrawStreams` reads the stream
  from live memory instead of from aux;
- program states are prepared before submission (the renderer dereferences the translated program);
- the context's command allocator is installed in `submit_record` the first time a context exists;
- `SyncSurfaceData` carries the game's two `SceGxmNotification` structs, vertex first;
- `present_frame` presents the surface the *runtime* names in the `NewFrame` record's
  `DisplayFrameInfo`, not the last `SetContext` surface: on a frontend frame those differ, and the
  latter is a buffer the game only cleared (ANOM-016). `pitch` in that struct is in pixels - the
  renderer multiplies it by four to compare against a surface's byte stride;
- `wait_until_complete` reports a creation command that has not completed as "not bound" instead of
  letting a later record bind an empty slot.

| Variable | Effect |
|---|---|
| `W2048_LIVE=1` | Create the session and render live (`make LIVE=1` build). Long runs must also pass `--spin-limit 0`: the loading screen legitimately spins on `sceKernelGetProcessTime`, and the default backstop ends a 400M-block run at about 191M, in the loading screen, with 50 frames instead of 375 |
| `W2048_PORT_NOMAP=1` | Memory mapping off (see "Memory model") |
| `W2048_LIVE_WINDOW=1` | Show the window (hidden by default) |
| `W2048_LIVE_QUIT_TEST=<n>` | Close through the quit path after n frames |
| `W2048_LIVE_DUMP_FRAME=<n>[,<n>...]`, `W2048_LIVE_DUMP_DIR=<dir>` | Measure every image the listed frames drew into plus the swapchain (best of 4); write PPMs. A comma list is what makes a *series* one run (ANOM-016) |
| `W2048_LIVE_ASSETS=<dir>` | Overrides BOTH the directory that holds `shaders-builtin/` and the writable cache root (the old single root); default: see "Where the program reads and writes (checkout vs installed)" |
| `W2048_LIVE_SYNC=1` | Submit the sync opcodes the port skips by default (`SignalSyncObject`, `WaitSyncObject`), i.e. run the stream without the skip list |
| `W2048_LIVE_WINDOW` note | `W2048_TRACE_LIVE=1` prints each submitted opcode and each frame flush/present boundary |

### Stopping a live run: SIGTERM, and why the teardown is skipped

Two things made a live run outlive every attempt to stop it, and both are fixed in the port:

1. **SDL owned SIGTERM.** `SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)` installs handlers
   for SIGINT/SIGTERM that turn them into an `SDL_EVENT_QUIT`, and nothing in a headless live run
   pumps events. `timeout 600` and `timeout 900` therefore returned without stopping anything: the
   handler swallowed the signal, the futex wait resumed, and two runs were still alive 88 and 55
   minutes past their own timeouts. The frame host now sets `SDL_HINT_NO_SIGNAL_HANDLERS` before
   SDL starts, and `w2048_live_start` installs its own handler that ends the process
   (`std::_Exit(1)`) - the same thing the replay tool does, and for the same reason.
2. **The renderer's teardown deadlocks once frames have been presented.** `w2048_live_stop` used to
   `delete resources` and `destroy_session`. Measured: a run with 719 frames stops at the
   `delete resources` line and never returns (the driver parks its own worker threads - `[vkcf]`,
   `[vkrt]`, `[vkps]` on llvmpipe - and the device's allocator waits for them); a run with no
   records at all (100M blocks, still loading) tears down completely. So the teardown is skipped at
   exit: the guest region and the device go with the process, and the shader pipeline cache has
   already been written by the per-frame check in `VKState::swap_window`, which is the only thing
   the destructor would have saved.

Verified: `timeout -k 2 15 <run>` ends at 15 s with exit 124 and no process left; a 240M-block run
that presents 719 frames ends by itself in 29 s with exit 0; a 100M-block run with no records ends
by itself too. Use `timeout -k <secs>` in any scripted run anyway: SIGTERM asks, SIGKILL is what
guarantees it.
| `W2048_LIVE_SKIP=<opcodes>` | Drop opcodes before submission |
| `W2048_LIVE_NOPRESENT=1` | Submit the stream, never present |

The summary line reads `live: <records> records (<silent> silent, <failed> failed, <n> not bound,
<n> sync skipped), <frames> frames, <presented> presented`.

**Running it: the live binary has no required flags (2026-10-24).** `build/w2048-recomp-live
<eboot> --assets build/game/data` is the whole command. A `LIVE=1` build sets five defaults before
parsing its arguments, each with `setenv(..., 0)` so an environment variable the caller already set
still wins:

| default | turned off by |
| --- | --- |
| `W2048_LIVE=1` (renderer) | `W2048_LIVE=0` |
| `W2048_LIVE_WINDOW=1` (visible window) | `--headless` |
| `W2048_FN_DISPATCH=1` (function dispatch) | `--block-dispatch`, `W2048_FN_DISPATCH=0` |
| 60 Hz pacing (`realtime_vblank = 1`) | `--deterministic`, `--no-pacing`, `W2048_REALTIME_VBLANK=0` |
| no block budget (`~(u64)0`) | `--blocks N` |

Two consequences worth knowing before scripting one. **A live run no longer stops on its own**: with
no `--blocks` it runs until the window is closed or it is killed, and the SIGTERM handler exits with
`_Exit`, so a `timeout`-killed live run prints no summary. And `W2048_LIVE=0` only works because
`gxm_live_start` treats `0` as off - it used to test for "variable absent", which a defaulted build
can never produce.

A parity check on this binary is `--deterministic --headless --blocks N`: at 400M blocks that run and
`w2048-recomp --blocks 400000000` with `W2048_FN_DISPATCH=1` agree exactly on `blocks run`,
`IR instructions` and `files` (7,144,179,605 / 1,864 / 642,962,089). `--block-dispatch` gives "0
semantic calls, 0 delegated" from `W2048_TRACE_FN=1`, which is the check that the override reached
the dispatcher.

The game's control schemes (WipEout / Racer / Touch & Tilt) and what each button does are in docs/notes/gameplay.md.

**Window and input.** `w2048_live_frame` pumps SDL events once per guest frame; quit and window-close
set a flag that the scheduler checks every 65,536 blocks (`gxm_live_should_quit()`). Keyboard and
SDL3 gamepad map to Vita button bits through `w2048_live_read_pad` -> `gxm_live_read_pad` (neutral
when `LIVE=0`: buttons 0, sticks 128), sampled when the guest calls the import. The SceCtrl contract
follows Vita3K's `ctrl_get`: `sceCtrlReadBufferPositive` blocks until the next vblank and then
returns the number of 32-byte `SceCtrlData` records it filled - one per vblank since that port's
previous blocking read, at most `count` - one vblank (16,667 us) apart in time, sticks centred in
digital mode; `sceCtrlSetSamplingMode` returns the previous mode and rejects mode > 2 with
`SCE_CTRL_ERROR_INVALID_ARG`; port > 1 is `SCE_CTRL_ERROR_NO_DEVICE`. Locked by
`src/runtime/tests/test_ctrl.c`. `W2048_TRACE_INPUT=1` prints pad changes, and since 2026-10-25
the touch path too (`input: touch down/up at window x,y`) - a click that never becomes a touch and a
click a screen ignores are one line apart, and a hidden window is exactly where the first happens;
`W2048_LIVE_INPUT_TEST=1`
holds CROSS.

Pad facts (task-80, ANOM-088; verified in code, no pad on the dev machine): one pad at a time (the first
SDL gamepad found; hot-plug is retried, throttled), mapped through SDL's gamepad database, so an unknown
pad needs an `SDL_GAMECONTROLLERCONFIG` entry; the user needs read access to `/dev/input/event*`.
Sticks are 0..255 with centre 128 and no deadzone. The Vita's shoulder buttons are L/R = 0x100/0x200;
`SCE_CTRL_L1/R1` (0x400/0x800) are PS TV/DS4 bits and nothing maps there (Vita3K ctrl.cpp:226 does the
same for the shoulders). Constants are `VITA_CTRL_LTRIGGER/RTRIGGER` in port_live.cpp. The Q/E path was
not confirmed by a live `W2048_LIVE_INPUT_PUSHKEYS` run (task-82 run saw no change in the trace).

**Window title (task-82).** Refreshed about once per second: `W2K48-RECOMP | Vulkan | 59.4 FPS (16.8 ms) |
960x544 (1x) | Bilinear | AF 1x | windowed`. FPS is the delta of `tally.presented` (frames handed to
`port::present_frame`, counted on the present side) over the wall time since the last title, not guest
vblanks; ms is its inverse. The present side formats the string; the event-pumping (guest) thread applies it
in `poll_live_events`, so `SDL_SetWindowTitle` has one caller thread. The nav controller's recording title is
kept as a prefix. `W2048_TRACE_TITLE=1` logs each applied title as `title: ...`.

The keyboard leans on the *shape* of the Vita's diamond, not on a WASD habit, and it is read from
**key events the frame boundary saw**, not from `SDL_GetKeyboardState`:

| Vita | keyboard | pad |
| --- | --- | --- |
| Cross | Space | south (A) |
| Circle | Backspace, Escape (and `C`) | east (B) |
| Square | `X` (and `Z`) | west (X) |
| Triangle | `Y` (and `V`) | north (Y) |
| d-pad | Arrow keys | d-pad |
| Start / Select | Return (or keypad Enter) / Tab (or right Shift) | start / back |
| L / R (`SCE_CTRL_LTRIGGER`/`RTRIGGER`, 0x100/0x200) | `Q` / `E` | left / right shoulder (L1/R1 in SDL names) |
| L3 / R3, PS | `F` / `H`, `P` | stick clicks, guide |
| (nothing) | `U`, `O` (unbound since 2026-11-20; were 0x100/0x200) | analog triggers (unbound; the Vita has no L2/R2) |

`SDL_GetKeyboardState` was the first implementation and it failed two ways: SDL only updates that
array on its *platform* path, so a synthetic `SDL_PushEvent` never reaches it (which makes the
window's input impossible to test without a human), and a key held when the window loses focus stays
down for ever. Tracking `SDL_EVENT_KEY_DOWN`/`KEY_UP` into a `bool key_state[SDL_SCANCODE_COUNT]`
costs one array, is the same data for real presses, and clears on `SDL_EVENT_WINDOW_FOCUS_LOST`.
It also let `update_live_input` drop its `SDL_PumpEvents` call, which the guest's per-poll path was
paying for nothing.

`W2048_LIVE_INPUT_PUSHKEYS=<key>@<first_frame>-<last_frame>` presses a key **through that same
path** - a real `SDL_EVENT_KEY_DOWN`/`KEY_UP` pushed at those frame boundaries - so the whole chain
can be verified headlessly: event -> scancode -> `key_state` -> button word ->
`sceCtrlReadBufferPositive` -> the guest's state machine. `<key>` is a name (`space`, `enter`,
`escape`, `x`, `up`, ...) or a scancode; omit `-<last>` to hold it. Verified at 2.2B blocks: Space
for frames 2420-2580 (guest time 42-44 s, the window the `W2048_PAD` differential used) reports
`buttons 0x4000` and moves the frontend from 6 scenes / 6 draws to **12 scenes / 123 draws**.

`W2048_LIVE_INPUT_TRACE=1` turns a *human* navigation into a replayable one, which is the only way
a screen nobody can script gets investigated. It records every real key and mouse transition with
the frame it arrived on, writes each completed press in the syntax the push switches take the
moment it closes (so a run that ends in a fault still leaves a usable log), and prints both specs
at exit:

```
live: input-trace: click 883,480@4800-4806
live: input-trace: key 27@6300-6330
  W2048_LIVE_INPUT_PUSHCLICK="640,392@746-755;287,149@1358-1361;..."
  W2048_LIVE_INPUT_PUSHKEYS="44@1279-1286"
```

Both `PUSHKEYS` and `PUSHCLICK` take a `;`-separated list (up to eight entries). A recorded
sequence reproduces the screen the human reached, headlessly and deterministically - the six-press
sequence it captured for the `profile` screen is what reproduced ANOM-045 without a window.
`W2048_TRACE_INPUT=1` (or the same switch) also prints the panel coordinate a click becomes
(`input: touch 526,302 of 960x544 -> panel 1053,605`), which separates "the tap never arrived" from
"the screen ignored it".

Routes used to be kept as fixed-frame `.nav` files in exactly that syntax, replayed by a
`run-navigation.sh` script. Both are gone; the navigation harness (`tools/nav.py`,
docs/notes/navigation_harness.md) replaces them with recipes that wait on state gates instead of frame numbers.

### Does the *frontend* react? A recipe that gives a trustworthy answer

Three things made this question produce a false negative once (task 39: "a pushed Cross does
nothing"), and all three are cheap to avoid:

1. **Confirm the input was delivered before concluding anything.** `W2048_TRACE_PAD=1` prints every
   pad read with the value it delivered (`pad: read #1992 t=33086815 us buttons=0x00004000`), and the
   `pad` line in the run summary counts the reads and how many had a button down. A screen that
   ignores a pad it was given is a different fault from an input path that delivers nothing.
2. **Key the frame you look at to guest time, not to a frame number.** Frame indices are per-run:
   `W2048_TRACE_FRAME_TIME=1` prints `frame-time: frame N guest_us U vblank V`, and the same frame
   number is a different moment in a run with different pacing. In one title-screen run frame 2,400
   was guest 31 s and frame 4,000 was guest 78 s.
3. **Look at the right swapchain image, and do not use a colour count as a screen fingerprint.** Each
   dump writes `swap0..3` plus the surfaces; the presented image alternates. A distinct-colour count
   also runs *backwards* between screens here: the title's triangle-grid background has ~1,580
   colours and the flat-dark Game Mode menu ~720, so "722 colours" said "title" when it was the menu.
   View the image, or compare two frames pixel by pixel.

With those three, the state of the frontend is answerable from a live run: a Cross at guest ~33 s
takes the title screen to **GAME MODE** (verified by picture), and the Game Mode screen itself is inert
(ANOM-037).

`W2048_PAD` scripts the pad, so a non-live run can press a button at a known guest time:
`W2048_PAD=<buttons>[@<start_ms>[-<end_ms>]][,...]`, buttons in the SCE_CTRL_* bits written in
decimal or hex (START 0x8, CROSS 0x4000, CIRCLE 0x2000, TRIANGLE 0x1000, SQUARE 0x8000, directions
0x10-0x80, triggers 0x100/0x200, SELECT 0x1). Entries are matched in order, the last match wins,
and an entry with no range is held from time 0. The script overrides the live pad while an entry
is in force; the parsed entries are printed once at the first read.

## The shader cache

Files and in-memory module maps are keyed `{version}-{program_sha256}-{inputs_sha256}`. The inputs
hash covers the target, `maskupdate`, the ten `FeatureState` flags the translators read, and the
stage-relevant half of `shader::Hints` (fragment: colour format and 16 texture formats; vertex: 16
vertex-texture formats and the attribute list, serialised field by field because
`SceGxmVertexAttribute` has a padding byte). `is_srgb` is not in the key: in Vulkan it is a
specialization constant.

`precompile_shader` cannot name a variant from a program hash alone and returns `nullptr`, so the
10,680-file census cache is never consulted. Every translation logs
`Generating <stage> shader <program_sha256> (inputs <inputs_sha256>)`; collect those lines from real
runs to build an AOT cache later. Details: docs/notes/r2-shaders.md.

## Shader manifest (recording side, step 1 of the first-start precompile)

Policy (2026-11-25): the repo may ship a manifest of **factual metadata only**: no shader bytes, no
SPIR-V/GLSL, no USSE disassembly, nothing derived from GXP analysis beyond a key. On first start the
user's own build will translate each entry from the user's own game files. This step is the recorder and the format; replay and
the progress bar come later.

**Recorder.** `W2048_TRACE_SHADER_MANIFEST=<file>` (patch `vita3k-shader-manifest.patch`): `load_shader_generic` (every Vulkan variant request, before the disk-cache check, so a warm
`.spv` cache still records) and the pipeline-recipe site in `compile_pipeline` append records through
`renderer::manifest_record_*` (`shaders.cpp`). A mutex guards the sink; each record is flushed as it is written;
an existing file with the same header is extended (records reloaded for dedup), another shader version is
refused. Records are appended in encounter order; **`tools/shader_manifest.py merge F -o F` produces the
canonical sorted file** (`check` fails on a non-canonical order). Variants reached only through
`read_pipeline_recipes` or preloaded modules (warm cache, no draw that requests them) are not recorded, so a coverage run
starts from an empty cache. Off by default (no env, no file, no cost beyond one static check).

**Normalised key (ANOM-112, patch `vita3k-shader-key-normalise.patch`, last entry of the series, `shader::CURRENT_VERSION` 15 -> 16).** The
16-slot texture hint array is context-wide, so a unit the program does not sample used to enter the inputs hash with whatever format was last
set on it. `get_shader_inputs_hash` and the manifest's `vtex16`/`ftex16` now both use `normalise_texture_hints` (`shaders.cpp`): a unit the
program samples (its SAMPLER parameters and dependent samplers, the list `shader::get_program_input` builds) keeps its base format
(`& 0x9F000000`) plus the `& 0x7000` swizzle for the 1-/2-component bases, exactly what `gxp_parser.cpp:406-512` reads; every other unit is
`0xc000000` (U8U8U8U8_ABGR). The two keys agree and the function is idempotent, so a replay that feeds a recorded line back recomputes the same
hash. Version 16 means a v15 cache or manifest is ignored, not misread. Evidence it is safe: pub-28 (no SPIR-V differs inside any group, 2842 records).
Residue: an "anonymous" sampler used only by a texture-query instruction and absent from both lists would be read from a normalised (default)
slot; none occurs in the pub-28 data.

**Format `w2k48-shader-manifest 1`**: ASCII, LF, one record per line, space-separated fields, all numbers and hashes
lower-case hex without prefix. Records sorted: `V` lines, then `F`, then `P`, each by plain string order.

```
w2k48-shader-manifest 1
shader-version 15                      shader::CURRENT_VERSION; a change invalidates the manifest
target spirv-vulkan
V <vid> <prog> <tag> <mask> <vtex16> <attrs>
F <vid> <prog> <tag> <mask> <colorfmt> <ftex16>
P <phash> <vvid> <fvid> <prim> <rp> <blend> <tc> <flags> <streams> <rec>
```

- `prog`: sha256 of the GXP program bytes (the cache's program hash; a hash is metadata). `tag`: `-` or `masked-fetch1`
  (the `-masked-fetch1` shader-version suffix: that variant also forces `direct_fragcolor`). `mask`: `maskupdate` 0/1.
- `vtex16` / `ftex16`: the 16 `SceGxmTextureFormat` values of the hint array, comma separated. `colorfmt`: the
  fragment `SceGxmColorFormat` hint. `attrs`: the vertex attribute list as the inputs hash serialises it, `stream:offset:format:components:reg`
  comma separated, `-` if empty. These are exactly the hashed hint fields, so the user's build recomputes the inputs hash.
- **Not recorded**: target (header), the ten host-GPU `FeatureState` flags (the replay recomputes them for the
  actual GPU, so one manifest serves every GPU), the inputs/lookup hashes, any shader output.
- `vid`: first 16 hex of the sha256 of the record body after the id (`<kind> <prog> <tag> ...`), a feature-independent name
  of the variant; `P` references variants by it.
- `P` (one per pipeline recipe the pipeline cache writes; `phash` = the recipe's 64-bit pipeline key): `prim` the
  `SceGxmPrimitiveType`; `rp` = render-pass key `format,force_load,force_store,is_color_transient,no_color`;
  `blend` = the 8 `VkPipelineColorBlendAttachmentState` fields; `tc` = `vert_texture_count,frag_texture_count`;
  `flags` = four 0/1 digits `is_frag_color_used,has_no_effect,frag_has_no_output,is_maskupdate`; `streams` =
  `stride:indexSource` list; `rec` = the fixed-function state prefix of `GxmRecordState` (everything before `vertex_streams`:
  program hashes, cull/depth/stencil/polygon state), raw hex.
- **Left out of `P` on purpose**: `attribute_infos` (the translator's analysis of the GXP: the replay gets it by translating
  the vertex variant), the vertex attribute list (identical to the vertex variant's `attrs`: same `hints.attributes`),
  the inputs and lookup hashes (GPU-feature dependent), and any `VkPipelineCache` blob (driver/GPU specific).
- Layout caveat: `rec` is a raw struct image (host layout of `GxmRecordState`); it is bound to `shader-version`.

Tool: `tools/shader_manifest.py merge A B... -o OUT | stats FILE | check FILE` (stdlib). `check` asserts per-field length
limits (64 chars for a key, 1024 for a comma list, 2048 for `rec`) so that no shader bytes can ride along, that every
`P` references recorded variants, and that records are unique and sorted. Publishability: the private repo's `<private>/scripts/check_publishable.sh --paths <file>` (run from this repo).

## What a replay can validate

- **Pixels**, wherever the per-draw digest shows the capture carries every read exactly and the
  SPIR-V matches. Measured: the warning window 17 of 17 display pairs byte-identical; across three
  windows (180-199, 2740-2759, 2760-2779) 28 of 60 display pairs and 40 of 40 offscreen HDR pairs.
- **Structure only**, for content the guest CPU writes between flushes. The one measured case is the
  H.264 decoder's frame: texture `0x77afd000`, format `0x90003000` (`YVU420P2_CSC1`), 960x544x1.5
  bytes. All 32 differing display pairs differ only in that texture; where it had not changed, the
  composed surface was byte-identical, which also verifies the port's YUV sampling.
- **Nothing that needs the sync objects**: replays skip them (D20).

### A live capture currently replays black, and the reason is the uniform blocks

Measured on a race frame captured from the live sink (2026-10-29, `W2048_CAPTURE_START=16500`,
4,102 commands, 578 draws, all 105 world textures present after `gxm_capture_texture` was added):
every colour surface read back 0.00 % non-black, 0 draws failed, 0 were unbound, and the shaders
compiled. The capture is not missing geometry - the vertex and index streams travel inline in the
record (`TypedKind::DrawStreams`) - it is missing the **matrices**: of 935 distinct uniform blocks
the frame binds, **907 are all zero and the 28 that are not hold values like 1.0e24**.

The writer snapshots guest memory **one snapshot per 4 KiB page, first write wins** (the property
that makes a capture a snapshot at all). A uniform block does not live in its own page: the vertex
block ring is eight pages rewritten every draw, so the capture keeps each page as it was at the
frame's start and the replay transforms every vertex with zeros. Textures are unaffected because
they are written once and then only read - which is why adding them changed nothing about the black
frame and was still necessary.

**Fixed** the same way the streams are carried: a uniform block now travels inline in its record as
`TypedKind::UniformBlockBytes` (aux `{u32 address; u32 size; u8 bytes[size]}`), the executor writes it
into guest memory before submitting, and the writer no longer asks for the block's page at all. The
executor must *not* apply the draw-stream rule that rejects a range outside the captured pages: the
bytes are in the record, so the page is irrelevant, and demanding it rejected 540 of a race frame's
records (measured: 0 unbound -> 540 unbound -> 0 again once the check was narrowed to the guest
region).

Measured on a race frame captured at 16,500 (4,206 commands, 578 draws), replayed in ~60 s:

| | before | after |
|---|---|---|
| surfaces non-black | 0.00 % (every one) | 41.14 % of the 960x544 frame, mean RGB 14/16/16 |
| records that could not bind | 0 | 0 |
| uniform blocks carrying zeros | 907 of 935 | 0 of the blocks the draws read |

The **display** surface still reads 0.00 %: it is written by the present/copy step, which a replay
skips (D20), so a replay is a *structural* oracle and the presented image is not one of the things it
validates. That is enough for pass attribution and decode comparisons, which is what it is for.

## Instruments

| Instrument | Side | What it shows |
|---|---|---|
| `W2048_TRACE_DRAW=1` | emulator, replay | Each draw's inputs and bindings, the points where it returns without drawing, and `port-trace: frame N closed` markers on the same stream; align traces by marker, never by line number |
| `W2048_FRAME_HASH=<path>` `_FROM`/`_TO`=<frame> `_SYNC=1` | live port | One line per presented frame in the window: `frame N guest_vblank V hash H present sADDR all C surfaces K <sADDR:WxH:hash:centreRGBA ...>`. `hash` is the xxh64 (RGBA order) of the surface the game handed to the display (the oracle); `all` chains every colour surface drawn that frame and is informational (never-written regions of intermediate surfaces hold uninitialised GPU memory, ANOM-060). Costs ~70 ms/frame inside the window (readback + `waitIdle` per surface), nothing outside it; `_SYNC=1` adds a `waitIdle` per frame outside it (it changed nothing in the A/B test). Env read once. Compare with `tools/frame_hash_diff.py`; `perf_bench.sh framehash` is the packaged run |
| `W2048_DIGEST=<range>`, `W2048_DIGEST_OUT=<file>` | emulator, replay, live | One canonical line per draw (programs, state, target, draw parameters, index/uniform/stream content hashes) and per texture binding. Ranges: `1`, `5-9`, `1-`. Set `_OUT` on the emulator, whose guest thread otherwise writes into digest lines |
| `compare_digests.py` | offline | Match draws by identity (same producer) or, with `--neutral`, by position with guest addresses stripped (emulator vs runtime; `state` is not compared because it hashes guest pointers). `--frame N`, `--verbose`, `--quiet`; exit 1 on any difference |
| `W2048_IMAGE_DIGEST=<range>`, `_OUT` | emulator, replay | Per draw: target image readback digest, five texel samples, provenance (`last=`), image instance id and creation frame, load/store ops, SPIR-V hash; per frame: render targets and their Vulkan formats |
| `compare_frames.py` | offline | Pair PPMs by `<prefix>.frame<F>.surf<addr>.ppm`; mean difference, share of differing pixels, worst channel; `--png` (amplified difference), `--view`, `--match` (each frame against every frame of the other side) |
| `--inspect-draws N --inspect-skip M` | replay | Decoded state, attribute layout, first vertices and uniform blocks of chosen draws |
| `W2048_TRACE_UBO=1` | runtime | Small heap `memcpy`/`memmove`, uniform reserve/set entry points with source words, the slot each draw uploads, a change-only checksum of the composition matrix block per frame (matrix-global cache addresses `0x816aaef8`/`0x816b5470` are APP_VER 01.00; 01.04: `0x816b9938`/`0x816c3eb0`; task-44) |
| `W2048_TRACE_RACE=1` | runtime | One line per distinct track profile the engine asks for: `race: profile=... mode=0x... "<mode>" race="..." track="<track>" reversed=N [ok|NO TRACK]`. Printed from the FIOS open/stat/exists path, so it names the selection a run actually started (or that the descriptor at `0x8153fe00` was never written) - the check a traced navigation is validated with |
| `W2048_TRACE_FRAME_TIME=1` | runtime | `frame-time: frame N guest_us U vblank V` at every `NewFrame` |
| `W2048_TRACE_GXM=1` | runtime | GXM HLE decisions, including render-target lookup misses. A begin-scene line names the scene's target buffer and size, and each display-queue entry prints its twelve descriptor words plus the `frame base=` the runtime derives from the last scene (ANOM-016) |
| `W2048_TRACE_LOOP=1`, `W2048_TRACE_EXEC=1` | replay, renderer | The replay's per-command loop; the renderer's executor |
| `W2048_TRACE_SAVE=1` | runtime | Every save-data and `sceIo*` call with its arguments and its answer, plus the dialog's status (the boot's save step branches on the import results; docs/notes/hle-abi.md) |
| `W2048_TRACE_BLOCK=<addr>` | runtime | Register dump whenever the block at addr runs, with the block index - r0..r12, sp, lr, cpsr, and s0..s3 as both bits and floats (a frame-time or geometry question is about the s-registers); `W2048_TRACE_BLOCK_FROM=<block>` ignores hits before that block and `W2048_TRACE_BLOCK_HITS=<n>` changes the 200-hit cap (ANOM-022: a late frame, not boot) |
| `W2048_WATCH_FROM=<block>` | runtime | With `--watch`: stay silent and keep re-baselining until that block. Guest memory is recycled, so the watch also prints bytes as hex and should include the object's vptr word (ANOM-022). Honoured by **both** report sites - the block check and the one after an import - since 2026-10-24; before that a write made by an HLE import was reported outside the window (ANOM-033), and since 2026-10-26 the two sites are one implementation |
| `W2048_WATCH_VALUE=<hex>` | runtime | With `--watch`: report only the transition after which the range's first word holds that value, and keep doing so for the whole run (the 24-change cap is for a *busy* address, and a filtered watch is not). This is the instrument for "who wrote this one wrong value into this stack slot": a window narrow enough to stay under the cap can miss a write that happened millions of blocks earlier, and an unfiltered watch stops after 24 unrelated frames (it is how ANOM-042's corrupting store was named) |
| `W2048_WATCH_MAX=<n>` | runtime | The unfiltered change cap, default 24 |
| `W2048_TRACE_FIOS=1` | runtime | Every FIOS read and write: handle, guest buffer, length, the file's size, the host pointer and the path. Added to name the transfer behind a live trap (ANOM-011) |
| fios warnings (always on) | runtime | `fios: this is not a file name: "..." at 0x...` when a requested path holds a control byte or `<`/`>`, and `fios: stalled: N requests in a row for "..."` at 1,000 - once each, at the moment it happens. A guest that hands over raw document text as a path, or polls for a file it cannot get, used to be visible only in the end-of-run summary (ANOM-033) |
| `W2048_TRACE_UNIFORMS=1` | runtime | The parameter shape of every `sceGxmSetUniformDataF` write (category, type, component count, array size, resource, offset, element size and stride) - the census that says which uniform layouts the game actually uses. The uniform block rules and the two 3D defects an audit found are in docs/notes/gxm-3d-pipeline.md |
| `W2048_TRACE_PAD=1` | runtime | Every `sceCtrlReadBufferPositive` with the guest time and the button word it delivered (silence sampled once a second of reads), and a `pad` line in the run summary with the read count and how many carried a button. The frontend's answer to a press can only be judged after this says the press arrived (ANOM-037) |
| `W2048_TRACE_TOUCH=1` | runtime | Every `sceTouchRead`/`Peek` that carried a touch, with the port and the report it handed the guest (`active`, x, y, force); silent reads are sampled once a second. The counterpart of `W2048_TRACE_PAD` for the touchscreen, which the frontend's menus are built around |
| `W2048_LIVE_INPUT_PUSHCLICK=<x>,<y>@<from>[-<to>]` | live port | A left-button press through the real path - `SDL_EVENT_MOUSE_BUTTON_DOWN`/`UP` into the queue, which is what the touch mapping reads - at window pixel (`x`,`y`) for the given frames. Verifies event -> window pixel -> panel coordinate -> `SceTouchData` without a human at the mouse, the same way `W2048_LIVE_INPUT_PUSHKEYS` does for the keyboard |
| `W2048_LIVE_PUSH_CLOSE=<ms>` | live port | Pushes `SDL_EVENT_WINDOW_CLOSE_REQUESTED` from an SDL timer `ms` into the run - the event a title-bar X produces, from outside the frame loop - and the run must stop with `stopped: window closed / quit requested`. This is how the close path is checked without clicking |
| `W2048_TRACE_DRAW_STATE=<n>` | runtime (all three producers) | For the first n draws: the fragment program object, its **blend record** and whether the patcher was given one at all, the `is_native_color` bit the translation keys on, the Vulkan attachment that came out (`enable/src/dst/op/asrc/adst/aop/mask`), and every bound fragment texture with its descriptor, data address, format, size and type. This is the state that decides "does this quad blend"; ANOM-027 asked it of the font passes |
| `W2048_SKIP_DRAW_PROGRAM=<object>[,<object>]` | runtime | Record no draw whose fragment program object is listed, i.e. remove one pass from the picture. A screen built from several passes over one atlas (a flat vertex-colour quad, a textured glyph quad and a coordinate-writing pass all sample the same font texture) cannot be attributed from the picture; the pass that painted a rectangle is the one whose removal removes it (ANOM-027) |
| `W2048_AUDIO=0`, `W2048_LIVE_AUDIO_TEST_TONE=1` | live port | Keeps the host audio device shut / pushes one second of 440 Hz through the real sink and reports how fast the device drained it. The sink, the guest's silence and why are in docs/notes/audio.md |
| `W2048_TRACE_TRAP=1` | live port | Installs a `SIGTRAP` handler that prints `backtrace_symbols_fd` before re-raising. Every frame of the port's own `Unhandled access` trap lands here (`gsignal` -> `mem.cpp:649` -> the caller), which is how ANOM-011 was traced to a FIOS read |
| `W2048_TRACE_TEX_RANGE=<lo>-<hi>` (hex) | runtime | At each draw, for every bound fragment texture whose data address is in the range: `texrange: t= draw=# fp= unit= desc= data= head= mid= tail= nonzero= first=` - FNV hashes of the first 0x8000 bytes of guest memory *at record time*, split into head (to the first 4 KB page boundary), interior pages and tail, a non-zero byte count and the first 16 bytes. Answers "what had the game written when it issued the draw", to compare with `W2048_TRACE_TEXUPLOAD` (task-83, ANOM-089) |
| `W2048_TRACE_WRITE_RANGE=<addr>,<size>` (hex) | live port | Arms, the first time a `W2048_TRACE_TEX_RANGE` texture is seen, a read-only page trap over the range: `[trap-write] ...` per guest write fault (offset, thread, guest PC/LR, last HLE name, present frame, guest time; first 400, re-armed by a helper thread so a burst logs its first store per ~30 us). **It perturbs**: its protect segment merges with the texture cache's own over the same pages, so every slot of a ring is marked dirty by any write and a missed-dirty defect disappears; use it for the writer's PC, not for the picture |
| `W2048_TRACE_VIS=1` | live port | GPU visibility queries: per resolve, the number of queries and (buffer, index) groups, whether each buffer has a GPU mapping and the mapping method; per result word landed in guest memory, its address and count (`vita3k-visibility-trace.patch`, task-87, ANOM-090) |
| `W2048_TRACE_RESERVE=1` | live port | Every guest range the runtime declares to the port's allocator (`live: reserve <base> + <size>`). Five lines at startup are correct: the C heap, the memory-block zone, the scratch page, the **per-thread TLS blocks** (0xA3000000, ANOM-036) and the loaded image |
| `W2048_TRACE_STRINGTABLE=1` | runtime | The localized-string registry: each construction, each `setLanguage` call and each lookup, with the registry's language, its hash, `+0x80`/`+0x84`, and every loaded table node's name and hash (ANOM-012) (any address cited for it in notes is APP_VER 01.00; 01.04: ctor `0x8106b690`, setLanguage `0x8106bb6e`, registry global `0x8151cdb0`; task-44) |
| `W2048_TRACE_THREAD_START=<hex>[,<hex>...]` or `1` | runtime | Each thread start with its name, entry, argument size and the argument block's words, plus every pointer in that block as an object and its vtable (entries that land in code are marked `*`). A job thread's argument is its job object, so this is how a worker is identified from the outside (ANOM-015) |
| `W2048_TRACE_LIVE=1` | live port | Every submitted record (`live: op <n> kind <k> submit`) and each frame flush/present boundary |
| `W2048_TRACE_LIVE_FRAME=<n>[,<n>...]` | live port | The same `live: op ...` lines (now with the record's first four payload words), but only for the listed frames, plus `live: frame <n> trace start`. One frame of a long run is otherwise unreadable (ANOM-016) |
| `W2048_TRACE_LIVE_TIME=1` | live port | Where a live run's wall clock goes: at exit, the wall time, the load phase, the presenting phase, the frame callback and its parts (input, `flush_scene`), the guest's time between frames, and `render_frame` + `swap_window` totals. This is the instrument that named ANOM-019 (docs/notes/performance.md) |
| `W2048_TRACE_SURFACES=1` | runtime | Every `sceGxmColorSurfaceInit`: the surface struct, the **guest buffer it names**, format and size. The only place a frame buffer's address appears (ANOM-016) |
| `W2048_CAPTURE_SECONDS=<n>` | recorder patch | A wall-clock deadline for a Vita3K capture session, so a run that stalls still flushes what it recorded (`src/renderer/patches/vita3k-recorder.patch`) |
| `W2048_TRACE_IMPORTS=1` | runtime | libc-edge warnings: a division by zero in `ldiv`, an unsupported `sscanf` conversion |
| `W2048_TRACE_MATH=1` | runtime | `hle: <fn> r0=<value> s0=<value>` on entry to the single-argument float imports, to catch a calling-convention mismatch |
| `W2048_TRACE_MISS=1`, `W2048_TRACE_MISS=<text>` | runtime | A path the run does not have, with the guest address that asked and the stack words that look like return addresses; with `<text>` only matching paths, plus the format that produced a matching string (ANOM-015) |
| `W2048_TRACE_MATRIX=1` | runtime | The ortho builder's `s0/s1`, the `+0x29` flag and the destination word at `FUN_812e8528` entry and after `0x812e856e`; the Vita3K write-watch patch prints the same two points (ANOM-010) (addresses above are APP_VER 01.00; 01.04: ortho builder `0x812f2140`, beq `0x812f2182`, fall-through `0x812f2184`, taken `0x812f223c`; task-44, 21c9a49) |
| `W2048_TRACE_SCENE=1` | runtime | The scene/draw trace wrappers in `src/overlays/scene_trace.c` (see below): a periodic track/entity subtree dump and per-frame branch counts for the draw dispatcher |

### Scene and draw tracing (`src/overlays/scene_trace.c`)

`scene_trace.c` is not an overlay in the `guest_overlays[]` sense: it defines 15 strong
`guest_fn_<entry>` wrappers that each test `W2048_TRACE_SCENE`, and fall straight through to the
mechanical body (`guest_fn_gen_<entry>`) when the variable is unset, so the default path is one
predicted branch per call. When it is set, the wrappers print a periodic track/entity subtree
(`dump_subtree`, every 200 frames from frame 1300) and per-frame branch counts for the draw
dispatcher `FUN_812f35d2` (`[f35d2-sample]`, frames >= 2000).

Two limits worth knowing before trusting it: the frame windows are hard-coded in the file, so it is
a snapshot of one question (the attract-mode scene graph, task 64) rather than a general instrument;
and because it replaces functions at link time without rows in `guest_overlays[]`, its calls do not
appear in the `W2048_TRACE_FN=1` counter the other overlays are checked with. It is linked into every
build and costs nothing when the variable is unset: measured on task 64's baseline, the gated version
is what took the 15 wrappers from unconditional to one branch each.

Known blind spots: the per-draw readback in `--inspect-draws` does not wait for the device and reads
0.00 % even on lit frames (ANOM-102); live digests carry no payload hashes (ANOM-101); the digest
compares guest-side inputs, not created host objects; an in-frame image readback reflects submitted
work only. The pixel-chain instrument menu is in the black-screen log; none of it was needed.

## Measurement traps

Each of these produced a convincing false result once.

- **The emulator's reference PPMs are BGR, our replay's are RGB.** Read as RGB, the emulator's
  `frame2850.surf60604aa0.ppm` has mean 62.0/44.8/123.9 while its own log line reports
  123.9/44.8/62.0 - the same three numbers with the first and third swapped. Our dumps of the same
  surface (`pass.ppm.frame16500.surf92604aa0.ppm`, 95.5/28.2/59.4) do match their log, so the two
  writers disagree with each other, not with the renderer. The check is free and it is the only
  reliable one: compare the file's channel means against the `mean RGB` the recorder printed for the
  same surface before judging any hue (GUARDRAILS 57, same family as the `A8B8G8R8` texture dump).
- A substring test for `"0.00% of pixels non-black"` also matches `"100.00%"`.
- A skipped reference dump left its surface list standing, so the next dump reported the union of
  every frame since.
- A capture window gate counted the boundary before testing it, shifting every frame by one.
- Inspecting the first draws of a capture hit the only two texture-less draws ("binds zero
  textures"); use `--inspect-skip`.
- The digest's `draws a/288/b/c` is the index count: 288 indices are 96 triangles.
- "Non-black" is not "right": the scene-state re-push took a surface from 0.01 % to 23.70 % and was
  still wrong.
- Two captures of the same screen can replay differently: each is a flush-time picture of memory.
- One frame pair's contents appeared swapped between emulator and replay in one A/B run
  (ANOM-008).

## Known gaps

- ~~Live rendering needs `W2048_PORT_NOMAP=1` (ANOM-007)~~ - not true; the default double-buffer mapping ran 150,000 frames (<scratch>/long-run/20261108T094723Z).
- ~~The precomputed-state draw path is stubbed~~ - fixed in `callgraph-66`: the handle carries its
  primitive type, index data/count and vertex streams, and the state's programs, uniforms and
  textures are used for that draw without being copied onto the context (see "Precomputed draws,
  texture snapshots and the colour-surface guard").
- The uniform-path divergences in ANOM-003.
- `replay --assets` does not check its directory.
- The externals are taken prebuilt from Vita3K's build; rebuilding them from `external/` is a later
  cleanup (bitcode and native must not mix).
- The emulator becomes unstable after about 2-4 minutes: the game faults on the codec imports
  Vita3K stubs (`sceVideodecQueryMemSize` "fake size", `CodecEngineAllocMemoryFromUnmapMemBlock`
  "fake vaddr", `Error receiving H264 frame: AVERROR(EAGAIN)`). The runtime will hit the same imports
  (PLAN item 8 (c)).
- Emulator content by frame, as measured: warning screen in the 180-199 window (fading); the intro's
  car as H.264 video at 2740-2779. A reference dump `<scratch>/refboot/ref-frame176-image5.ppm` shows a
  rendered intro shot at frame 176; how that numbering relates to the capture windows is not
  reconciled.

**Texture cache: partial edge pages (ANOM-089, task 84).** The port runs the cache with `use_protect = true` (`port_state.cpp`; `W2048_TEXTURE_PROTECT=0` goes back to hashing). A texture of 4 or more host pages is then not hashed: it is write-protected on the whole pages strictly inside its data and re-uploaded when a store there faults, so a guest store to its partial head page `[start, align_up(start))` or tail page `[align_down(end), end)` is never seen (the cache's comment: "assumes a big texture is modified entirely or replaced"). The Zone-race lighting ring (three 256x32 RGBA8 slots, 32 KB apart, each starting 0xab0 into a page, first 0x2C4 bytes rewritten every frame by `FUN_81026f52`) was uploaded once per slot and never again, so the floor alternated between three frozen snapshots. `vita3k-texture-edge-pages.patch` adds `edge_hash` per cached texture (hash of the texture's own bytes in those two ranges only, layout-independent) and uploads when `dirty` or the edge hash changed; textures with aligned edges and the hash path are unchanged. Measured (task 84, `recipe_zone_event_start`, seed 43, floor-patch metric of task 81, last 69 frames): jumps > 15 between neighbours 38 -> 0; each slot now uploads `changed` whenever the meter data changes (17 times over the run, `W2048_TRACE_TEXUPLOAD=1`). Cost: ~580 distinct textures take the edge path, ~4 KB hashed per bind on average.

## Texture coordinate normalization

GXM stores the texture's normalize mode in **control word 3, bit 31**. The API is
`sceGxmTextureSetNormalizeMode(texture, mode)` and it stores `mode >> 31`, so the argument that makes
a texture *unnormalized* is `0` and the one that makes it normalized again is `0x80000000`; `1` is
not "on". (`callgraph-57`)

- Our runtime answered **-1** for both `sceGxmTextureSetNormalizeMode` and `...GetNormalizeMode`
  until `callgraph-57` registered them; `gxm_texture_set_unnormalized_coords` existed but was wired
  to nothing, so a guest ask was silently discarded and the descriptor kept `normalize_mode = 1`.
  `src/runtime/tests/test_gxm_texture.c` pins the contract (13 suites green).
- The vendored renderer only *logged* the flag (`texture.cpp:489`) and `configure_sampler` hardcoded
  `unnormalizedCoordinates = VK_FALSE`. The port now honours it, carried as
  `src/renderer/patches/vita3k-unnormalized-texture.patch`: clamp-to-edge on both axes, NEAREST filters,
  `mipmapMode = NEAREST`, `minLod = maxLod = 0`, anisotropy off - Vulkan rejects an unnormalized
  sampler that is not clamp+nearest+lod-0. The log line is bounded to one per distinct descriptor
  shape, at most 16 per process.
- Not exercised yet: `sceGxmTextureSetNormalizeMode` is called **0** times in 16.28M imports of the
  campaign-path run (`W2048_TRACE_IMPORT_CENSUS`), and no unnormalized warning is printed anywhere.
  The import census is the cheap check before building on the flag.

## Measuring a frontend frame

`W2048_LIVE_DUMP_FRAME=<n> W2048_LIVE_DUMP_DIR=<dir>` makes the live run measure every surface of
frame `n`, write each as a PPM, and print the 960x544 render target and the swapchain with their
non-black percentage and mean/max channel values. The first frontend frame measured this way
(frame 300 of a 400M-block run) is **uniform white**: 100 % non-black, mean 255/255/255, and exactly
one colour in 522,240 pixels in both the render target and the swapchain. The offscreen surfaces of
the same frame (480x272 and three at 240x136) are 0.00 % non-black, so the frontend is drawing into
small targets and compositing to white.

One frame cannot say whether that is WipEout's white transition or draws saturating the target, and
the variable takes a single frame number today - a comma list is the next improvement, so one run can
show the progression (ANOM-016).

## The race-frame differential

Both producers can now be made to capture **the same moment** without a frame number, and the two
frames can be compared draw by draw. This section is the procedure and the measured result of its
first use (2026-10-29).

### Capturing the same moment

`W2048_CAPTURE_ON_RACE=1` arms a two-stage trigger. Stage two is the gate: the first frame that
issues at least `W2048_CAPTURE_MIN_DRAWS` (default 200) draws. Stage one - the engine asking for a
track profile - is reported on **our** runtime (its `sceFios` calls carry the entry name) and only
*logged* on the emulator: the game's own `libfios2` resolves a fios path in guest code, so the path
that reaches `Vita3K`'s `io::open_file` is the archive and never `TrackProfiles`. Measured over
17,616 frames of the emulator's attract mode: the boot, the intro and every menu peak at **29**
draws per frame, and the first 3D frame draws **602**. The threshold therefore has a 20x margin.

`W2048_TRACE_RACE_TRIGGER=1` prints each frame's draw count, which is what measures that margin.
`W2048_DIGEST_FOLLOW_CAPTURE=1` takes the digest window from the capture, so one run yields both the
capture and the digest of exactly the frames it holds - the frame number cannot be named in advance.

```sh
# emulator (the user navigates; --frontend qt is the one that takes input)
W2048_CAPTURE=$PWD/work/dumps/vk-race/qt-race.capture W2048_CAPTURE_ON_RACE=1 \
W2048_CAPTURE_MIN_DRAWS=200 W2048_CAPTURE_FRAMES=1 W2048_DIGEST_FOLLOW_CAPTURE=1 \
W2048_DIGEST_OUT=$PWD/work/dumps/vk-race/qt-race.digest \
W2048_REF_PPM=$PWD/work/dumps/vk-race/qt-race \
    Vita3K/build/linux-ninja-clang/bin/Release/Vita3K --frontend qt -r PCSA00015 -l 2

# ours, replayed with a digest and a frame dump
W2048_DIGEST=8176-8180 W2048_DIGEST_OUT=/tmp/our.digest \
    ./build/renderer/replay --assets Vita3K/build/linux-ninja-clang/bin/Release \
    --capture <scratch>/dumps/race-triggered/capture --dump-frame /tmp/our.frame
```

The frames this produced are the "EMPIRE CLIMB / NO WEAPONS - RACE" event card with the track
preview behind it: emulator 4,970 (373 draws, 320 into the HDR world target), ours 8,176 (409 draws,
353 into it). Pictures: `<scratch>/dumps/vk-race/ref-4970.png` (emulator) and
`<scratch>/dumps/vk-race/port-8176.png` (ours). Ours has the card right and the world wrong: black sky,
black statue, black ground, a hard-edged black wedge across the bottom right.

### Comparing them

Draws cannot be compared position by position (the two frames issue a different number), so align by
**what the draw is**: the draw parameters plus the *content hash* of the index buffer. On the first
pair that shared 214 of the world-pass geometries.

**Program identity is not comparable as the digest prints it** (GUARDRAILS 61). Normalising the
patcher's generated fields, and rebuilding the identity from the USSE code alone
(`src/renderer/tools/compare_captures.py`), gives:

| | emulator | ours |
|---|---|---|
| world-pass draws | 320 | 353 |
| geometries drawn on one side only | 4 | 8 |

Two tools measure different halves, and both were needed:

| Measurement | Tool | Result |
|---|---|---|
| shared geometries, and the program code and render state of every draw | `compare_captures.py` | 233 shared; **146 / 168** same program code (65 unresolved); **229 / 233** same render state |
| vertex stream bytes and uniform blocks of the shared geometries | `compare_digests.py` aligned by geometry | **183 / 183** streams identical, **171 / 183** uniforms identical, over its own 214 shared meshes |

The unresolved 65 are geometries whose program bytes are not fully in the emulator's capture (its
recorder truncates a body occasionally, and a program created before the capture window is not in it
at all). The program tally is the one figure that needs care: a **patched vertex** program's code is
*generated*, so a difference there can be two patchers emitting different instruction sequences for
the same layout rather than the engine choosing a different material - the 22 differences left are all
of that shape (same fragment code, different vertex code). An earlier run of this comparison reported
"183 of 214" for the same field; it counted one draw per geometry through the digests instead of every
draw, which is why the tool is now the authority.

So **the work submitted is the same**: same meshes, same index data, byte-identical vertex streams,
the same camera (a differing camera would move every uniform block, and it does not), and the same
fragment code wherever the two patchers agree. The twelve uniform differences are one shared 216-byte
block, identical across all twelve meshes on each side and different between the two runs - a
scene-level block, not a per-mesh one.

The tools are `src/renderer/tools/compare_captures.py` (geometry, program code, per-draw state,
from the two captures) and `compare_digests.py` (streams, uniforms, textures, from the two digests);
the former was validated the way GUARDRAILS 23 asks - run against the **pre-fix** capture it reports
the five `blend emu 1 / our 0` draws and exits 1, and against the post-fix capture it exits 0;
pictures are `compare_frames.py`, which pairs the `.ppm` dumps by name and writes amplified
differences - and whose docstring carries the channel-order and bytes-per-texel traps, neither of which
this game's `U2F10F10F10` scene target survives.

The remaining dimensions the digest cannot compare yet, all of which the *captures* do carry:

- **per-draw render state** (blend record, depth funcs, cull, z offset/scale, region clip): the
  digest folds it into `state`, together with the guest surface pointers, so `state` never matches
  between two runs (`compare_digests.py` excludes it for that reason). The `SetState` commands are in
  both captures with their payloads, so it is decodable without another run.
- **draw order** within a target.
- **state commands one side never sends**: the emulator's frame carries one `VisibilityBuffer`
  command, ours none, while `VisibilityIndex` appears 21 times on both. Our capture records state
  outside the frame window only for creations, so a visibility buffer set during scene setup before
  frame 8,176 is not in the replay at all - a capture-completeness gap to close before reading a
  missing command as "the guest never called it".

### Per-draw render state, decoded from the captures

The `SetState` payloads are in both captures, so the state a draw actually ran with can be compared
without a new run. The layouts are ours (`src/runtime/gxm.c`: region clip at `data+2`, viewport as
seven `u32` from `data+2`, depth func/write and polygon mode as `u8 is_front` at `data+2` then the
value at `data+3`, cull/two-sided at `data+2`, and the blend attachment in a fragment program
command's kind-7 `aux` as `{u32 1; VkPipelineColorBlendAttachmentState}`).

Compare the **multiset** of state per geometry, not the first draw: of 242 geometries per side, 35
(emulator) and 38 (ours) are drawn more than once and 18 and 20 of those with different state between
their draws. With the multiset:

| | result |
|---|---|
| shared geometries | 234 |
| identical state, ignoring `PolygonMode`, `VisibilityBuffer`, `VisibilityIndex` | **226 / 234** |
| `PolygonMode` | ours sets it (69 front / 4 back, every value 0 = `TRIANGLE_FILL`); the emulator never sets it. 0 is the API default, so the effective state is the same |
| `CullMode`, `DepthWriteEnable` on two geometries | ours sets 0 where the emulator leaves the default, which is also 0 |
| `VisibilityBuffer` | in the emulator's frame (stride 96), **absent from our capture, so every draw differs** |
| `blend` on 5 draws (4 geometries, 18-60 indices) | the emulator has blending **enabled**, we have it **disabled**, and those draws bind a fragment program our build never creates |

### What the five blend draws led to

The emulator's frame uses fragment programs `753c76dd` and `3079371e`; neither appears anywhere in our
capture, and the meshes that should use them are drawn with `a440f03a` / `fa9d49b2` - programs that
exist on both sides for *other* meshes - with blending disabled, because the blend record belongs to
the fragment program.

The cause is measured, not guessed: `GXM_MAX_PATCHED_PROGRAMS` was a fixed 128 entries for patched
vertex *and* fragment programs, both create paths took the first free slot and **returned success
when there was none**, and `find_patched_*` then missed, so no `Program` state command was emitted and
the draw kept the program bound before it. One navigation to the race makes 520
`sceGxmShaderPatcherCreateVertexProgram` and 253 `CreateFragmentProgram` calls
(`W2048_TRACE_IMPORT_CENSUS=4000`), so 392 vertex and 125 fragment programs were silently unusable.
Both tables grow with `realloc` now (GUARDRAILS 56).

### Still open

`VisibilityBuffer` is in the emulator's frame and not in ours. Our recorder keeps state outside the
frame window only for creations, so a visibility buffer set during scene setup before the captured
frame is not in the replay - that has to be settled before the missing command is read as "the guest
never called it". The port uses the visibility buffer as an occlusion-query pool
(`vulkan/scene.cpp`, `beginQuery`), and the guest reads its contents, so a renderer without one draws
without occlusion results.

## Precomputed draws, texture snapshots and the colour-surface guard

Three contracts the runtime and the port have to keep across a race/menu transition
(`callgraph-66-strict-precomputed-isolation`, verified by `<private>/navigation/attract-exit-race-exit.nav`).

**A precomputed state belongs to a `sceGxmDrawPrecomputed` call and only to it.** The reference's
`gxmDrawElementGeneral` (`sceGxmDraw`/`sceGxmDrawInstanced`) never reads
`precomputed_vertex_state`/`precomputed_fragment_state` and answers `SCE_GXM_ERROR_NULL_PROGRAM` when
the context's own program is cleared; `sceGxmDrawPrecomputed` resolves
`fragment_state ? fragment_state->program : context->state.fragment_program`. `record_draw` now takes
`is_precomputed` plus the precomputed *draw* handle and reads `vstate`/`fstate` only for that shape,
and it never copies the borrowed uniforms, textures or vertex streams onto the context - a copy made
a later regular draw read a precomputed material's buffers. A change of shape (either direction) or of
the borrowed state marks programs, uniforms and textures dirty so the bindings are re-emitted.

**A bound `SceGxmTexture` is a snapshot, not an address.** The guest builds these 16-byte records in
its own stack frames (`FUN_813f10c4` fills a 16-slot array on its stack, calls
`sceGxmPrecomputedFragmentStateSetAllTextures`, and returns before the draw), so a draw that re-reads
the address reads matrices and the previous material's descriptors - the
`Unnormalized texture sampled with texel coordinates (3542x3577...)` lines. The context's units and
`GxmPrecomputed` now carry the 16 bytes copied at bind time, and the emission writes those bytes.
`...SetAllTextures` keeps only the units its fragment program declares as samplers
(`SCE_GXM_PARAMETER_CATEGORY_SAMPLER`'s `resource_index`, the reference's `gxp::get_textures_used`)
whose record also decodes as a texture with a real data pointer; `FUN_813f10c4` leaves the unused
slots as uninitialized stack bytes. Pinned by `src/runtime/tests/test_gxm_draw_program.c`.

**A cached colour surface whose stride or bytes-per-pixel differs is a different allocation.**
`retrieve_color_surface_as_texture` relaxes `tiling != info.tiling` for an exact address/dimension
match, because an offscreen image view is already a 2D texel array - but the local version of that
relaxation also bypassed `info.stride_bytes != stride_bytes`, so when the race's 8-bpp
`R16G16B16A16Sfloat` target at `0x92604aa0` was freed and the menu allocated a 4-bpp texture there,
the menu draw was handed the stale HDR surface's view. The branch now requires the same stride and
the same bytes per pixel, and it **names** every refusal once per `(address, stride, cached stride)`
on stderr as `SURF_CACHE_REFUSED:` - the invariant is what makes the next sighting a fact.

Measured on the verified route (12,000 frames, both streams captured): `2048 - Event 1`/tower
reached, the race renders with its HUD, `0` unnormalized-texture warnings, `0`
`SURF_CACHE_REFUSED`, and all 64,388 logged lookups at `0x92604aa0` are the menu's own
`stride=3840/3840` with no success on a mismatch. The stride mismatch that the guard forbids does not
occur on this route, so the check shows "no false hit", not "the guard fired". The title screen's two
preview panels still show a static rainbow mosaic - unaffected by each of the three changes above and
recorded as ANOM-051.


## GXM barrier census (task 18 step 0, 2026-11-07)

`W2048_TRACE_GXM_CENSUS=1` (gxm.c) counts the guest-visible renderer points per frame. Measured over a 14000-frame deterministic run:
sceGxmNotificationWait once per race frame (the game waits on the notification an EndScene carried three frames earlier, slot ring of 3 at
the notification region); sceGxmFinish, DisplayQueueFinish, transfers and SyncSurfaceData never; unmap and shader-patcher release only at
teardown/load (frames 10562, 13624); default-uniform ring wraps 0.036 (vert) / 0.017 (frag) per race frame.


### Task 18 steps 1-2 (sync mode, 2026-11-07)

Live uniform blocks travel as `TypedKind::UniformBlockBytes` (bytes copied at bind time) and the executor hands the renderer a host
pointer (uniform-snapshot patch); texture dirty tracking protects before it reads (texture-protect-order patch). Framehash PASS,
texupload sequence byte-identical (10564 uploads). `W2048_TEXTURE_CACHE_SIZE=64` renders differently from frame 11841 with and
without the protect-order patch (a race frame binds > 64 distinct textures; 256 passes with 1290 evictions).

## Async submit thread (task 18 steps 3-4, 2026-11-07)

`W2048_LIVE_ASYNC=1` (the default for a realtime run with a window since task 18 step 8, see the last subsection of this section; `W2048_LIVE_ASYNC=0` forces it off) moves the renderer half of every guest call onto one host thread (`w2048-submit`, in `port_live.cpp`).
What was built:

- **Queue**: a single-producer single-consumer ring of 8192 `Job`s (Record / Fn / FrameEnd / Stop). Both directions wait spin-then-condvar (`Signal`,
  30 us spin; 400 us in lockstep; `W2048_LIVE_ASYNC_SPIN_US` overrides). A Record job owns its 32 data bytes and its aux; the thread runs the old
  `w2048_live_submit` body (`execute_record`: `prepare_program_object`, `program_ready`, `submit_record`, tally). The thread owns every Vulkan object, `tally`
  and the pacing tracker; the guest thread never touches them while it runs. A FrameEnd job is the renderer half of `w2048_live_frame_telem`
  (flush, present, pacing tracker, frame hash, dump); the guest half (input, quit test, nav, movie diag, `guest_take_vblank_wait_ms`) stays on the guest
  thread and keys on `g_guest_frames`, not `tally.frames`. The three program-created hooks, `set_target_fps` and the nav clock reset are ordered Fn jobs
  (arguments copied); `note_race_start` and nav's swapchain dump are waited Fn jobs.
- **Modes**: `W2048_LIVE_ASYNC_LOCKSTEP=1` publishes and waits after each job that reads guest memory when it executes (Draw, SetState Program / Texture /
  VisibilityBuffer, creates, maps, ...); pure scalar state records ride with the next waited job. `=2` waits after every job (strict). Without lockstep jobs
  are published at SyncSurfaceData, NewFrame, every 64 jobs and before any wait, and the guest may run `W2048_LIVE_ASYNC_DEPTH` (default 1; 2 reads vertex streams a frame late, see the verify subsection) frames ahead of the last retired
  FrameEnd (0 while the intro video plays). Off when `W2048_CAPTURE`, `W2048_TRACE_DRAW`, `W2048_TRACE_EXEC`, `W2048_LIVE_SYNC`, `W2048_LIVE_DUMP_FRAME`,
  `W2048_LIVE_DRAIN_MS>0` or `W2048_UNIFORM_SNAPSHOT=0` is set (a line says so). Banner on start: `live: async submit on (...)`.
- **Display gate** (DESIGN 4.3): `gxm_display_queue_add_entry` records the seq of the NewFrame job per entry slot; `run_display_callback` (both its callers) blocks the host
  thread until the submit thread retired it. **NotificationWait** (4.4 + section 13): `gxm_end_scene` records (address, value) -> seq of the SyncSurfaceData job;
  the wait drains only to that seq (a never-recorded pair is a full drain, counted: 3 per run, all at start). **Barriers**: `CENSUS_BARRIER` beside each
  barrier-class census counter (Finish, DisplayQueueFinish, unmap [after the unmap record], USSE unmap, destroy context / render target, patcher release /
  unregister / destroy); the guest pushes a no-op Fn job and waits. The census exit line compares census sum, barriers issued and barriers executed.
- **Thread time**: `W2048_TRACE_THREAD_TIME=1` prints a `submit-thread(w2048-submit)` row after each interval line (records / frame_end / other / idle, and the
  guest's waits by cause) and at exit; `thread.c`'s `tt_*` take a mutex because the pacing tracker calls `tt_frame` / `tt_interval` from the submit thread.
  `W2048_TRACE_ASYNC=1` prints one line per guest frame with the enqueue / retired sequence numbers.
- **Surface sync is ON in live**: `cc.disable_surface_sync` is the `Config` struct default (false, `config/state.h`), the memory mapping is double-buffer, so
  `enable_memory_mapping` is true; the start-up line prints it. `vita3k-surface-dirty-atomic.patch` makes the surface cache's `dirty` / `need_surface_sync` atomic.
- Steps 5-6 (verify mode, instruments, watchdog) are in the next subsection.

### Async verify mode, instruments, watchdog (task 18 steps 5-6, 2026-11-07)

**Verify mode** (`W2048_LIVE_ASYNC=1 W2048_LIVE_ASYNC_VERIFY=1`; slower, a measuring build knob, no Vita3K patch). At each live `Draw`, `gxm.c` declares the guest ranges the renderer will read
when that Draw executes (`gxm_live_verify_note`: vertex streams by the renderer's own length formula from `scene.cpp`, the index buffer, every bound texture via `gxm_texture_range`);
`port_live.cpp` hashes each range with XXH64 on the guest thread when the Draw is enqueued, and the submit thread re-hashes it just before the record executes (a difference is a
**mismatch**: the guest rewrote it inside the window) and again after (a difference is **torn**: it changed during the read). Ranges up to 16 KB (textures 4 KB) are hashed in full every time; larger ones
are hashed in full once per frame and re-checked within the frame only when one of 32 sampled words moved (a change confined to unsampled words of a large range inside one frame escapes; hashing
everything cost ~100 ms a race frame). The **uniform** class is informational: the record owns the snapshot, so a late read is impossible; the check counts how often the live guest block differed at execution
(about 55 % of uniform binds: the reason the snapshot exists). Textures that name a declared colour/depth surface are skipped (a render target the GPU samples is not guest memory). A mismatch prints the guest frame it was enqueued in, the guest frame at execution (how many frames ahead), the address and, for ranges up to 4 KB, the first differing bytes.
Exit summary: `[async-verify] ...` per class (mismatches by guest frames ahead 0/1/2/3+), mismatches by address, `RESULT`. Texture mismatches/torn while the intro/attract video plays are counted apart
(the decoder host thread writes the picture buffer in sync mode too, rule 10). Test knobs for validating the instrument only: `W2048_LIVE_ASYNC_WEAKEN=gate,notif` (skip the display gate / notification drain),
`W2048_LIVE_ASYNC_RING=<n>` (ring size), `W2048_LIVE_ASYNC_DELAY_US=<n>` (spin per Draw on the submit thread), `W2048_LIVE_ASYNC_VERIFY_LOG=<n>` (log lines per class, default 10).

Findings: the hazard is real. At the default DEPTH=2 vertex streams are read up to 2-3 frames late (framehash recipe: 50-230 mismatches a run; the bytes are the
game's per-frame fade alpha, +23 of a 24-byte vertex, rewritten in place two frames later: the game double-buffers, so a third frame in flight breaks it); at DEPTH=1 the vertex and index classes are clean over the
framehash recipe (6 runs) and nearly clean over a 17,500-frame run with 2,930 race frames (3 vertex mismatches, one of them inside one frame). Index buffers were never rewritten in the window. The only texture residue is the 12-16 MB picture ring (video, inferred). The default DEPTH is therefore 1.

**Instruments with async on** (each tested in a short headless deterministic run):

| switch | with `W2048_LIVE_ASYNC=1` |
|---|---|
| `W2048_TRACE_THREAD_TIME` | works: guest-side rows plus a `submit-thread(w2048-submit)` row; buckets sum to wall per thread |
| `W2048_TRACE_SUBMIT_SPIKES` | works: `spike_target` is the submit thread (set where the record executes); frames are present-side frames |
| `W2048_TRACE_RECORD_COST`, `W2048_TRACE_LIVE`, `W2048_TRACE_LIVE_FRAME`, `W2048_TRACE_LIVE_TIME`, `W2048_PACING_LOG` / `_TRACE_FPS` / `_TRACE_STUTTER`, `W2048_FRAME_HASH*` | work: they run in the record executor / `frame_render` on the submit thread |
| `W2048_PROFILE_FN` (SIGPROF) | works: the submit thread marks itself host (`profiler_mark_host_thread`), so its samples count as host time, not a guest PC |
| `W2048_TRACE_GXM_CENSUS`, `W2048_TRACE_LIVE_DRAWS`, `W2048_TRACE_RESERVE` | work: guest-thread counters |
| `W2048_TRACE_TEXUPLOAD`, `W2048_TRACE_TRAP`, `W2048_VULKAN_VALIDATION` | work: they fire on whichever thread runs the renderer code |
| `W2048_CAPTURE`, `W2048_TRACE_DRAW`, `W2048_TRACE_EXEC`, `W2048_LIVE_SYNC`, `W2048_LIVE_DUMP_FRAME`, `W2048_LIVE_DRAIN_MS>0`, `W2048_UNIFORM_SNAPSHOT=0` | keep auto-disabling async (they read guest memory at command time or need the order) |

**Watchdog**: on a stall the existing dump is followed by `async ring: enq / published / thread-visible / retired, frames enq/retired`, what the submit thread is running (job index, kind, opcode, state, how long) or that it is between jobs,
what the guest is blocked on (cause and how long), and a `SIGUSR1` backtrace of the submit thread beside the guest one. `W2048_LIVE_ASYNC_TEST_STALL=<present frame>` sleeps the submit thread 9 s there to prove it.

**Notification region**: `W2048_TRACE_NOTIF_REGION=1` page-traps the 4 KB region (`0xa4000000`) and re-arms after each hit. Over 17,500 frames: 0 guest reads, 17,151-20,691 writes (the three
slots; the writes are the renderer's own notification stores, not game stores, and nothing reads the region, sync or async; the page trap cannot see a read that immediately follows a write). **Reserve audit**: `w2048_live_reserve` runs only during runtime init (memory.c zones, the image) before the first record; it is now an ordered waited job if it is ever called later.
`w2048_live_get_frame` (no callers) reads the present-side counter atomically; `drawable_width/height` are constants in the port's frame host; `read_pad`/`read_touch`/SDL polling stay on the guest thread.

### Async submit: default on, soak, validation (task 18 step 8, 2026-11-07)

Layer: our runtime (`src/runtime/main.c`, `port_live.cpp`).

- **Default.** `main.c` sets `W2048_LIVE_ASYNC=1` (`setenv(..., 0)`, so an explicit value wins) when the run is realtime (not `--deterministic`, not
  `W2048_REALTIME_VBLANK=0`) and a window is up (not `--headless`, `W2048_LIVE_WINDOW` not 0, which is how `nav.py` headless runs say it). `W2048_LIVE_ASYNC=0` forces it off.
  The existing refusals in `async_start` (capture, `W2048_TRACE_DRAW/EXEC`, `W2048_LIVE_SYNC`, `W2048_LIVE_DUMP_FRAME`, `W2048_LIVE_DRAIN_MS>0`, `W2048_UNIFORM_SNAPSHOT=0`) still apply and print
  `live: async submit off: ...`. Checked by short runs (s8/modes/): default prints `async submit on`; `--headless`, `--deterministic`, `W2048_LIVE_ASYNC=0` print nothing; `W2048_CAPTURE` prints the refusal.
  Consequences: `tools/perf_bench.sh race` and `race-paced` (windowed) now measure the async path unless `W2048_LIVE_ASYNC=0` is in the environment; `framehash` is `--deterministic` headless, so its default-mode IDENTICAL
  result covers the synchronous path only, and the async path is covered by running it with `W2048_LIVE_ASYNC=1` (both IDENTICAL to the baseline, s8/fh-default, s8/fh-async).
- **Soak.** One windowed run, `W2048_LIVE_ASYNC=1`, `nav.py` with the intro skipped and 20 attract races queued, quit by `W2048_LIVE_QUIT_TEST=100000`: 100,000 frames in 1,696 s (about 28 min of guest time at 60 Hz),
  clean quit, no process left, no `watchdog-stall`, no crash, no `async submit off`. 14 `race: profile=` pairs (14 races) across the run; mean 64 fps at the 15.4-16.2 ms interval means from frame 10,000 to 100,000, no drift;
  guest heap 122.7 MB peak (119.3 MB in a 6,700-frame run); 383 frames over 33.3 ms and 46 over 50 ms in 100,000 (the 6,700-frame runs show 16-18 and 3-4). One burst of six texture-descriptor lines near frame 83,000 on stdout
  (`cache.cpp:477 Unhandled non-swizzled PVRT format`, then five `Unnormalized texture sampled with texel coordinates (3640x937 ...)`): the class of a garbage `SceGxmTexture` descriptor (the "bound texture is a snapshot" paragraph above),
  not seen in any 6,700-frame run; the screen was not looked at, so the visual state is not assessed. The open items (NGS stall, corruption after about 34k frames) did not show in this run (no stall dump; the burst is the nearest thing).
  The same 100,000-frame run with `W2048_LIVE_ASYNC=0` (s8/soak-sync, 1,716 s, binary of the same build) shows the identical burst at about frame 73,000: the same error line and eight `Unnormalized texture sampled` warnings (3640xN and 3791xN texel coordinates, base format 0x82000000). So it is **not async-related**; it is recorded as ANOM-064 and not investigated.
  Sync soak otherwise: no stall dump, clean quit, 3.24 % of frames over 22.2 ms, 147 over 33.3 ms, 53 over 50 ms (async: 1.90 %, 383, 46: the same direction as ANOM-063, fewer middle-sized stutters and more 33 ms-and-over frames).
  The nav log stopped printing screen changes after frame 38,168 in the async run (the races still started: 14 profile pairs in both runs); not looked into.
- **Vulkan validation.** The validation layer is off unless `W2048_VULKAN_VALIDATION=1` is set (Vita3K's default is on, which made submit ~4x slower, task-62). It needs `VK_LAYER_KHRONOS_validation`, which was not installed system-wide when this was measured; the copy shipped with the Android emulator
  (`VK_LAYER_PATH=<emulator dir>/lib64/vulkan/layers`, nothing installed) loads (`Enabling vulkan validation layers` in the log). 3,000 frames through the first attract race, async on and `W2048_LIVE_ASYNC=0`:
  both 16 messages, the same four IDs, no `Threading-*` and nothing at a queue or command-buffer call: `VUID-RuntimeSpirv-OpEntryPoint-08743` (10, then the layer's duplicate limit), `VUID-StandaloneSpirv-None-12295` (3),
  `VUID-StandaloneSpirv-OpEntryPoint-08721` (2) and `VUID-vkAllocateMemory-pAllocateInfo-01713` (1, a 256 MB allocation against a 246 MB heap). All four are shader-module / pipeline-creation or allocation checks that fire at start-up in the
  synchronous build as well. Limits: duplicates beyond 10 per ID are suppressed, no synchronization validation was enabled, and the window is one race start; absence of `Threading-*` is a weak statement about a thread-use hazard.

## The corruption detector and the long-run instruments (2026-11-07)

Layer: our runtime (`src/runtime/corrupt.[ch]`, the producer-side checks in `gxm.c`, the sink and dumps in
`port_live.cpp`). Built to catch ANOM-064 (garbage texture-descriptor burst after 70,000+ frames) and the rendering
corruption after ~34k frames in one long run (a private long-run script). **On by default, log-only**: nothing
it does changes what the guest or the renderer does (gates: `make test`; G3 identical to the baseline; presented
frame hashes identical to the pre-change HEAD build). `W2048_CORRUPT=0` turns it off.

**Classes** (`corrupt_class_name`; the first hit of a class is written in full, then every 100th as a one-liner, and a
per-class count is printed at exit as `corrupt : N hits, ...` - silent when there are none, so a healthy run's exit
report is unchanged):

| class | where it is checked | condition |
|---|---|---|
| `tex_format` | `corrupt_check_draw` in `gxm.c`, every bound fragment and vertex descriptor at each draw (the 16-byte bind-time snapshot, GUARDRAILS "SceGxmTexture descriptors are values") | base format / format0 not a GXM format (0x16, or a compressed/special code the SDK does not define) |
| `tex_dims` | same | width or height outside 1..4096 (base-2 fields for swizzled/cube, `size-1` otherwise) |
| `tex_mips` | same | more mip levels than the size allows (`(mip_count+1)&15` against floor(log2(max side))+1) |
| `tex_data` | same | data address below 0x81000000 or beyond guest memory |
| `tex_stride` | same | linear-strided texture whose stride (the Vita3K formula) cannot hold a row |
| `draw_vstream` | same, per draw | a vertex stream the program reads (offset + max_index*stride + attribute size, the renderer's own length formula) is not inside a declared GPU region (`gpu_region_covers`), or is over 64 MB |
| `draw_index` | same | index buffer not inside a declared GPU region |
| `draw_count` | same | index count > 1M or instance count > 65536 |
| `r_pvrt`, `r_unnorm` | spdlog sink on the default logger (`instr::RendererErrorSink`) | the renderer's `Unhandled non-swizzled PVRT format` and `Unnormalized texture sampled` records (ANOM-064's two lines); no Vita3K patch needed. `LOG_ERROR_ONCE` sites report once, so the count is "seen", not "how often" |
| `r_notmapped`, `r_unhandled`, `r_invalid` | same sink | `... not mapped`, any other `Unhandled`, any `nvalid` at warning level or above; recorded but they do not arm the dumps (some are normal while starting) |

A fragment-stage violation is reported only for units the fragment program samples (`program_texture_mask`), because
`SetAllTextures` leaves the others as stack garbage (rule 67). **The record** (`[corrupt] ==== frame F class C hit #N`):
detail line, the last draws' state (frame, issuing thread, caller lr, primitive, index buffer, programs, vertex stream
addresses, every bound descriptor's address and four words; 1 draw for a producer hit, 8 for a renderer hit, which
arrives a few draws late under async submit), the issuer thread and lr, every live guest thread (state, pc, lr, HLE
name and its last 8 block entries), the last 256 submitted commands (seq, opcode / flags / kind, first 4 bytes; kept in
a ring by `w2048_live_submit`, one store a record), `heap_verify` and the `[mem]` line. A renderer-side record reads
the heap from the renderer thread concurrently with the guest: confirm a `FAILED` there before believing it.
**Dumps**: a class marked "arms the dumps" starts one schedule per run segment: the first presented frame at or after
the trigger, the next 10, then one every 60 frames up to +600 (21 PNGs of the presented 960x544 surface,
`<W2048_CORRUPT_DIR, default work/corrupt>/corrupt-f<trigger>-<n>-f<frame>.png`, ~0.5 MB each; the pixel statistics pass reads a bulk copy of the staging buffer, because a byte-wise pass over that uncached memory cost ~180 ms, now a shot is ~20 ms; the frame-hash readback was not re-measured). A hit during a running
schedule is counted and logged but does not restart it; when it has finished, a later hit of a dump-arming class starts another, up to
`W2048_CORRUPT_SCHEDULES` (default 3) per run, so an early odd descriptor does not spend the only dumps. `W2048_CORRUPT_STOP=1`: after the 21st dump `live_quit_requested`
is set, so the run ends through the normal clean path (profiles and reports written).
**Screenshots**: `W2048_SHOT_EVERY=<frames>`, `W2048_SHOT_DIR`. **Flight log**: docs/notes/frame-pacing.md. **Stall capture**:
the watchdog's stall report (3 s without frame activity, repeated every 3 s) now also prints the NGS state (updates,
with the change since the previous report - "advancing" = starvation, "FROZEN" = a hang inside one update -, last and
longest update, voices playing, guard hits, audio-out lag), and once per stall episode (at most 5 per run) runs `W2048_STALL_HOOK` (a
`sh -c` string; `$1` = pid, `$2` = frame; also `W2048_STALL_PID/FRAME` in the environment) and reads the swapchain
images to `$W2048_STALL_DIR/stall-f<frame>.swap*.png` from a side thread once the hook has finished (so the screenshot is not in the perf profile). The hook the (private) long-run
script uses runs: `gdb -batch -p <pid> -ex 'thread apply all bt'` and `perf record -e cpu-clock:u -F 999 -p <pid> -- sleep 5`
+ `perf report` into the same directory. On this machine `ptrace_scope` is 1 (attach only to descendants); the runtime
calls `prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY)` on itself when a hook is configured (a per-process setting, the
system setting is not touched) and gdb then attaches; `perf_event_paranoid` is 2, which allows the user-space-only
event but not `-g`.
**Test switches** (compiled out of the release profile, `#if !W2048_RELEASE`): `W2048_TEST_CORRUPT_AT=<frame>`
(the detector's own copy of the first bound fragment descriptor gets format 0x16; the render is untouched),
`W2048_TEST_CORRUPT_RENDER_LOG_AT=<frame>` (the renderer's own `LOG_ERROR` macro logs ANOM-064's first line once from the presenting side: proves the sink is on the logger the macros reach), `W2048_TEST_STALL_AT=<frame>` / `W2048_TEST_STALL_SECS`, `W2048_TEST_AUDIO_LAG_AT=<frame>` (docs/notes/hle-abi.md).
**Validation:** the forced descriptor produced one `tex_format` record
and 21 PNGs and a clean stop; the forced stall fired the watchdog, the hook wrote the gdb backtrace (audio thread in
`hle_audio_out_output`) and the perf profile, and the screenshot; the forced renderer-log line gave one `r_pvrt` record with the 8 last draws, 21 PNGs and `r_pvrt=1` in the exit line; the forced lag shows as `alag` +200 ms and one underrun; 2,600 frames of
boot and intro had no false positive.

### Memory lifetime trace and the buffer coherence check (2026-11-08, ANOM-067)

Layer: our runtime (`src/runtime/memlife.[ch]`, hooks in `memory.c`, `gxm.c`, `gxm_live.c`) and the vendored renderer
(`src/renderer/patches/vita3k-buffer-coherence.patch`, `vulkan/renderer.cpp`; `git -C Vita3K apply --check --cached` passes). Built to
place the corruption that starts at the 10th track load of a long run (ANOM-067). Both are log-only.

**`W2048_TRACE_LOADCENSUS=1`** (stderr, default off, log only; ANOM-067): at each track load (the `race:` line, not the `Default_Profile` one) prints `[loadcensus] load=N frame=F begin`, then per import whose call count moved since the previous snapshot `lib::name calls=<delta> errs=<delta> lasterr=0x...` (errs = result 0xFFFFFFFF or 0x80000000..0x80FFFFFF), then one `gxm` line with used/capacity of the contexts, render targets, programs, surfaces, textures, patchers, patched vertex/fragment programs, precomputed states, sync objects, GPU regions, and `object_zone_used`. `object_alloc` also prints `gxm: [CRITICAL] object zone exhausted` once (unconditional) when the 4 MB GXM object zone runs out. Run it with `tools/attract_cycle_run.sh OUT recipe_attract_cycle 7000 300 NAV_CYCLE_LOADS=11 W2048_TRACE_LOADCENSUS=1` (~3 min). The `gxm` line also carries `free_blocks`, `deduped`, `released` (zone free-list blocks, create calls answered by an existing object, program objects freed). `W2048_TRACE_GXM_PROGRAMS` logs each Release with its refcount and caller.

**The texture table (`textures` in gxm.c, ANOM-069).** An entry is a host mirror of a 16-byte `SceGxmTexture` the game keeps in its own memory, keyed by the descriptor's guest address (`find_texture`, direct-mapped lookup cache in front of a linear `table_find`); only `gxm_texture_init_linear` creates one (every `sceGxmTextureInit*` routes through it), the setters/getters (`find_texture` x33) read and update it, and the guest descriptor stays the truth for the renderer (draw state copies the 16 bytes at set time, so nothing reads an entry at draw time). Vita3K keeps no such table: `init_texture_base` (SceGxm.cpp:1486) only memsets and fills the guest struct, and there is no destroy call. Measured (20-load cycle, `[loadcensus] ... texinit`): every new key is in the guest C heap (0x82xxxxxx), none in memblocks/stack/GXM zone; 150-650 new keys per load, and the keys repeat only partly (hits 3..667). The game carves descriptors out of its own pools, so the HLE sees almost no frees: hooking `heap_free`/`mspace_free`/`mspace_destroy` (`guest_free_hook`, memory.h) dropped only 104 entries in 20 loads. Fix: besides that hook, an entry is stale when the guest descriptor at its address no longer carries the entry's data pointer (`texture_entry_is_stale`), and when the table is full `textures_sweep_stale` drops those before it grows (>= 1/8 freed, else it still reuses the freed slots after doubling). Result: occupancy 353 -> 6,460 (pre) becomes 353..2,032 in a 2,048 table, oscillating, no growth trend. Census extras under `W2048_TRACE_LOADCENSUS`: `texinit hit= fresh= fresh_by_zone ...` (new vs existing keys per load), `texdropped_free= texswept= stale_now=`. Unit test: `src/runtime/tests/test_gxm_texture_free.c`.

**`W2048_TRACE_MEMLIFE=1`** (stderr, `[memlife] f=<present frame> ...`; one load / test per line, off = one load and a branch): `reserve`
(the runtime's zones), `block-alloc` / `block-free` (uid, base, size, type, name), `map <what>` (every `gpu_region_declare`: sceGxmMapMemory,
the USSE maps, the runtime zones; "declared" = forwarded to the renderer, "already covered" = inside a declared range and not forwarded) and
`unmap` ("declared entry, forwarded" or "NOT a declared entry: not forwarded"). After a new range the overlap report: `!! ... overlaps LIVE
map/block` (a block allocated over a live mapping or block; this should never print), `!! block freed while map ... is still declared`,
`reuse: ... over retired block/map ... extent lo..hi` with `exact`, `(new inside old)` or `PARTIAL` (straddles an older, differently sized range)
and the age in frames. A block is compared against freed blocks, a map against unmapped maps (a ring of 512). The discriminator for ANOM-067 is
`!!` and `PARTIAL` lines at the load where the picture breaks. Observed in a 12,000-frame run: the game
allocates and maps blocks together (map immediately after alloc), unmaps then frees (the unmap record is forwarded; `gxm_live_async_barrier`
waits for the renderer), and the allocator reuses holes at different sizes (`PARTIAL` is normal at the first reuse).

**Buffer coherence check** (`W2048_CORRUPT_COHERENCE_EVERY=<n>`, default 64, 0 or `W2048_CORRUPT=0` = off). Why buffers and not textures:
when this check was written the port created the texture cache with `use_protect=false` (every texture re-hashed at every bind); it now
runs with `use_protect=true` (`port_state.cpp`, `W2048_TEXTURE_PROTECT=0` reverts), so textures CAN go stale through dirty tracking - ANOM-089 was one,
fixed by `vita3k-texture-edge-pages.patch`; what the renderer trusts on a page trap are the trapped vertex/index buffers (DoubleBuffer mapping: `BufferTrapping::access_buffer`
returns the host copy of a clean buffer without reading the guest bytes). One clean hit in n is compared with the guest bytes of the page-aligned
range the protect covers (the only part a store is guaranteed to trap) and the copy's address with the mapping that covers it now; a mismatch with
`dirty` still false after the compare is logged `Stale trapped buffer ...` and becomes a `[corrupt]` record of class `r_stale_buf` (arms the
dumps). The unaligned head/tail differing is class `r_buf_edge` (`Trapped buffer edge`, no dumps: not trapped by design, informational). Skipped:
GPU-written storage buffers (`always_trap`). **Test**: `W2048_TEST_STALE_BUF_AT=<frame>` (reference profile only) flips one guest byte of a clean
trapped buffer behind the trap (direct mprotect + store), runs the check on it and puts the byte back: the check logged `Stale trapped buffer ... 1 of
20480 protected bytes differ ... buffer clean`, one `r_stale_buf` record, byte restored. **Texture cache size**: `W2048_TEXTURE_CACHE_SIZE=<8..4096>`
(already in the tree, `vita3k-texture-protect-order.patch`; capacity 4096 from `vita3k-texture-cache-size.patch`); the private long-run
script passes it for the eviction A/B.
**Cost and false positives:** `W2048_TRACE_COHERENCE=1` prints the check's own cost. At the default (1 clean hit in 64) a
6,700-frame paced race does ~3,100 checks, mean 74 us each (~0.04 ms of renderer-thread time per frame), so it is on by default; at `EVERY=1` (every clean
hit, 192,000 checks, 5.7 GB compared) there were 0 `r_stale_buf` and 0 `r_buf_edge` hits and the frame-time tail was unchanged (6 of 5040 frames >= 22 ms
against 5-13 in the plain runs).

## Where the program reads and writes (checkout vs installed)

`src/runtime/paths.c` decides once. CHECKOUT: `$W2048_ROOT`, or an ancestor of the binary holding `Makefile` and `src/`
(today's layout, unchanged). INSTALLED: anything else (`<prefix>/bin/w2048-recomp-live`, `/app/bin` in a Flatpak). Verified 2026-11-25:
a 20 M-block headless run in both modes ends with the same summary.

| What | CHECKOUT | INSTALLED |
|---|---|---|
| built-in shaders (read-only; `<dir>/shaders-builtin/vulkan` must exist or the run exits 1 naming the path - before, the NVIDIA driver crashed in `SinglePassScreenFilter`) | `cache/` (`make` copies them from the submodule) | `<prefix>/share/w2k48-recomp` |
| shader / pipeline cache (renderer `cache_path`; Vita3K's `static_assets_path` and `cache_path` are separate `Root` fields, the port sets them apart) | `cache/` | `$XDG_CACHE_HOME/w2k48-recomp` (`~/.cache`) |
| game (`eboot.elf`, `data/`): `--game-dir DIR` / `W2048_GAME_DIR`, `--assets` for `data/` only | `build/game/` | `$XDG_DATA_HOME/w2k48-recomp/game` (`~/.local/share`) |
| save data: `--savedata` / `W2048_SAVEDATA_DIR` win | `<assets>/../savedata` (`build/game/savedata`) | `$XDG_DATA_HOME/w2k48-recomp/savedata` |
| logs, `W2048_LOG_DIR` wins | `build/logs` | `$XDG_STATE_HOME/w2k48-recomp/logs` (`~/.local/state`) |
| survey roots (`--continue` or `--missing FILE`; any other run records nothing) | `data/missing-blocks.txt` | `<logs>/missing-blocks.txt` |
| `--snapshot-*` default file | `build/snapshot.txt` | `<logs>/snapshot.txt` |
| `nav.py` dump fallback (was `/tmp/nav_dump`) | `build/logs/nav_dump*` | `<logs>/nav_dump*` |

Diagnostics are opt-in: `pacing.log` only with `W2048_TRACE_PACING=1` (or `W2048_PACING_LOG=<file>`); the stall watchdog keeps its stderr
lines but writes `sync-stall.log` and `stall/` screenshots only with `W2048_TRACE_STALL=1` (default files in the log dir) or
`W2048_SYNC_LOG=<file>` / `W2048_STALL_DIR=<dir>` (`W2048_STALL_SHOT=0` still disables the screenshots). `make install PREFIX=... DESTDIR=...`
installs the live binary and `shaders-builtin`. The offline tools (`replay`, `shader-batch`) still take one directory for both.

## Graphics options (live binary)

The home of these facts (2026-11-09; commits 60c027e task-30, abaef82 task-31; census task-29). Layer of each claim
is named; "verified" means seen in a run on this machine (GTX 1080, Wayland, 2560x1440 desktop), "read" means read
from source only.

### The flags

| Flag | Env equivalent | Values | Default |
|---|---|---|---|
| `--res-scale M\|auto` | `W2048_RES_SCALE` | 0.5 to 8 in steps of 0.25, or `auto` | 1 |
| `--fullscreen` | `W2048_FULLSCREEN=1` | borderless desktop fullscreen | windowed |
| `--screen-filter NAME` | `W2048_SCREEN_FILTER` | Nearest, Bilinear, Bicubic, FXAA, FSR (case-sensitive) | Bilinear |
| `--aniso N` | `W2048_ANISO` | 1, 2, 4, 8, 16 | 1 (the Vita's look) |
| `--frame-counter` | `W2048_FRAME_COUNTER=1` | draw the frame number in the presented image and write the frame CSV | off |
| `--frame-log PATH` | `W2048_FRAME_LOG=<path>` | per-presented-frame CSV (implied `build/logs/frames-<time>.csv` with `--frame-counter`) | off |

**Present mode (task-116, ANOM-091).** The live port uses the stock preference (mailbox > fifo_relaxed > fifo: Fifo on the
development machine, log `Present mode: Fifo` and `port: present mode: ...`). `W2048_V3K_IMMEDIATE_PRESENT=1` selects Immediate;
`W2048_NO_FRAME_LIMIT=1` implies it (an uncapped run must not be capped by vsync). `--target-fps 120` alone does not: on a 60 Hz
display Fifo presents at 60 (benchmarks at 120 set the variable; `perf_bench.sh race-paced` does when `TARGET_FPS=120`).
Why and the numbers: docs/notes/frame-pacing.md "Present mode: Fifo by default".

Bad values exit 1 with one error line (verified, task-30 item C). All four reuse Vita3K's own implementation
unchanged (`res_multiplier`, the screen filters, the sampler's `maxAnisotropy`); `create_session` in port_state.cpp
copies them from the environment into the renderer config. No change to the Vita3K tree, no patch file. At the
defaults the output is unchanged: the framehash is b046578b023108b2 at frame 12000, identical to clean HEAD (task-30
item A, task-31 item A; GUARDRAILS 85). They work through `tools/nav.py` (it forwards unknown flags) and through
`--headless` runs. D72 is the decision.

### Frame counter and frame log (task-111, for video recordings, ANOM-091; verified)

`--frame-counter` draws, top-left of the presented image (the swapchain, after the screen filter and letterbox, so it shows at
any `--res-scale`, windowed or fullscreen), a black box with white 7-segment digits `FFFFFFF|V`: the frame number zero
padded to 7 digits, a bar, and the vblanks since the previous presented frame (0..9, clamped). The digit unit is 0.9 %
of the swapchain height (digit height ~4.5 % of it, 25 px at 960x544; readable on phone footage). The frame number is `tally.frames`, the count
of frames the present side has rendered: the same number as `frame-time: frame N` (`W2048_TRACE_FRAME_TIME`), the
flight log `f=` and nav.py's frame counter (checked: frame 500 is frame 500 in both). Drawing is our own code: `present_frame` in
src/renderer/src/port_commands.cpp records `vkCmdClearAttachments` rectangles into the swapchain pass that
`render_frame` leaves open, just before `swap_window`; no pipeline, no shader, no Vita3K change, no patch file.
Off, the cost is one branch on a function-local static in `present_frame` and one in `frame_counter_note`.

`W2048_FRAME_LOG` (`--frame-log`) writes `frame,guest_us,host_ns,vblanks,dt_us` per presented frame: `guest_us` is the
frame telemetry's guest clock (about 10 us off the `frame-time:` line, which samples at NewFrame), `host_ns` is
CLOCK_MONOTONIC read after `swap_window` returns (the `vkQueuePresentKHR` call), `vblanks` is the guest vblank count since the
previous presented frame (1 for the first), `dt_us` the guest time since the previous row. 64 KiB buffer, flushed every 300 rows
and at exit. `W2048_FRAME_COUNTER_SHOT=<frame>` reads the swapchain images back once after that frame (to
`$W2048_LIVE_DUMP_DIR/counter-f<frame>.swapN.png`; the ring holds the last frames, so a few of the images show the
counter): nav.py dumps read the game's surface, which has no counter. Seen on the attract loop (6732 rows, frame numbers
strictly increasing); default output unchanged (`--blocks 20000000` headless summary identical before/after).

### How the scale works (Vita3K layer, read; sizes verified)

`res_multiplier` scales every GXM render target, viewport, scissor and line width, including the game's 480x272 and
240x136 post-processing buffers; the game still sees 960x544. At 2x the trace prints 960x544 -> 1920x1088,
480x272 -> 960x544, 240x136 -> 480x272, 1024x1024 -> 2048x2048, 256x1536 -> 512x3072, 64x256 -> 128x512,
128x128 -> 256x256 (task-30 item B). `render_frame` samples the final 960m x 544m surface into the swapchain through
the screen filter, letterboxed to 1.765 (960/544).

The window follows the scale (task-31): windowed it is 960m x 544m pixels, resizable, clamped (aspect kept) to the
display's usable bounds (task-85: after creation the clamp is repeated with the decoration size from
`SDL_GetWindowBordersSize`, since usable bounds exclude panels but not the title bar, and `SDL_SetWindowAspectRatio`
960:544 is set so a WM resize keeps the picture free of side bars; tiling WMs and some compositors may ignore the
hint; fullscreen is untouched; the render scale stays as requested, only the window shrinks). One line
`port: window: client WxH px ... usable bounds WxH` is printed after 30 frames with the size the WM actually gave
(verified on COSMIC/Wayland, 2560x1440 usable: `--res-scale 1` -> 960x544; `2` -> 1504x852, aspect 1.765, chosen by the
compositor, not by us; borders reported 0 on Wayland). The 1080p case that showed side bars (client 1708x850) was not
reproducible here (no such display); a user resize rebuilds the swapchain through Vita3K's out-of-date/suboptimal path and
`render_frame` recomputes the letterbox (read from screen_renderer.cpp:436-462, 566; not exercised live). Fullscreen
uses the desktop size. HiDPI: no `SDL_WINDOW_HIGH_PIXEL_DENSITY`, so pixel size equals the requested size.
`auto` picks `s = min(W/960, H/544)` of the output, then `ceil(4s)/4` in fullscreen (the smallest quarter step that
covers the picture) or `floor(4s)/4` windowed (the largest that fits). One log line states the result:
`port: graphics: res-scale S (render WxH), window WxH drawable WxH, fullscreen, filter, aniso`.

| Output | Mode | Result | Status |
|---|---|---|---|
| 2560x1440 | fullscreen auto | picture 2541x1440 (1440 * 960/544), 2.75x, render 2640x1496 downscaled by the filter | verified (task-31 B4) |
| 2560x1440 desktop | windowed auto (headless run) | 2.50x, window 2400x1360 (usable bounds are below the desktop mode; they were not printed) | verified (task-31 B3) |
| 1280x800 (Steam Deck) | fullscreen auto | picture 1280x725, 1.5x (1440x816) | hand-computed from the rule, no such display |
| 1920x1080 | fullscreen auto | 2.0x | hand-computed from the rule, no such display |

### Anti-aliasing

- **What the game asks for (verified, task-29 Q1, task-30 item E).** All 14 render targets are created at frame 0 and
  the race reuses them. Six request 4X MSAA (`ms=2`): 480x272, three of 960x544, 1024x1024, 256x1536.
- **Colour surfaces downscale for 5 of the 6 (verified, task-30 E):** 480x272, 1024x1024, 256x1536 and two of the
  three 960x544 targets each have a colour surface with `scaleMode` 1 (the downscale bit). The sixth, a 960x544
  target (surface 0x816ae6d8, scale 0), shares its data address 0x93414aa0 with a scale-1 surface (0x816ae608), so
  its pairing is ambiguous: the trace has no surface address in the create-render-target line to settle it. Open.
- **Vita3K renders them at one sample (read, context.cpp:162-172, state_set.cpp:43-50),** so the game's own AA is
  dropped by default, here and in the reference. Whether the Vulkan images are multisampled at all is unverified.
- **Options.** SSAA through `--res-scale` is the AA option: 2x gives 4 samples per output pixel, a superset of the
  Vita's 4X, and the final downscale is an exact box filter only at 2x. `--screen-filter FXAA` is a post filter on
  top (it also softens the HUD and text; HUD not assessed, the frames checked have none). At 2x the edges, railings
  and text are crisper with no offset, seam or quarter-size image, and the bloom chain lines up (task-30 B, looked
  at frames 13000, 14000, 15000).
- **FSR.** It needs an RGBA8 swapchain; on any other format Vita3K falls back to bilinear (screen_renderer.cpp:586,
  read). This machine's swapchain is B8G8R8A8 (the dumps report B8G8R8A8Unorm), so FSR is predicted to fall back to
  bilinear here. Not run. The `port: graphics:` line logs the swapchain format that will decide it; the filter
  command is queued, so the line states the deciding format, not the filter object built.
- **Real Vulkan MSAA honouring the game's request: not done.** GXM programmable blending goes through shader
  interlock or input attachments, which would need per-sample handling throughout the renderer.

### Anisotropic filtering

The gate was the mipmaps (task-29 Q2). Of 1037 textures initialised in a 12000-frame run, 656 load with the race
(from frame 11494); 606 of those 656 (92 %) have more than one mip, all type 3, block-compressed formats
(0x83000000: 564, 0x87000000: 41), so mips are authored in the data. The largest is 2048x2048 with 10 mips, then many
1024x1024 with 9. The game sets a mip filter 38,400 times and a mag/min filter 62,441/38,432 times in the run (menus
included; the value, point or linear, was not recorded). The A/B (task-30 B, aniso 16 against 1) changes 78-84 % of
pixels, on every textured surface, strongest at grazing angles (arena floor, track, road markings), and also near
textures; it is not limited to distance. Vita3K enables it only for non-nearest samplers, and our unnormalized-texture
patch keeps unnormalized samplers non-anisotropic (texture.cpp:734). Default 1 keeps the Vita look.

### Cost (verified once, with a caveat)

Headless `--deterministic` (unpaced), 15005 frames, GTX 1080: 1x 79.8 s and 79.5 s, 2x 84.5 s and 85.6 s, so +6 to 8 %
(about 0.35 ms per frame). The run is guest-CPU bound, so this hides the GPU cost and does not predict a paced 60 Hz
result on a weaker GPU (2.75x is about 7.6x the pixels). Governor/EPP was not recorded (GUARDRAILS 82).

### Touch

`live_touch` maps window coordinates to drawable pixels (drawable/window ratio), then through the picture rectangle
`session->display->viewport_x/y/w/h` that `render_frame` sets for touch. A pointer in a bar gives no touch; rejection is
only on an axis that has bars, so 1x and 2x keep the old clamping. Checked with `W2048_TRACE_INPUT=1` (task-31 C):

| Run | Click (window) | Expected panel | Actual |
|---|---|---|---|
| 1x | 526,302 | 1053,605 | 1053,605 |
| 2x | 1052,604 | 1052,604 | 1052,604 |
| fullscreen 2560x1440, picture at x=9, 2541 wide | 1280,720 | 960,544 | 960,544 |
| fullscreen, in the left bar | 3,720 | no touch | no touch |

The plan expected about 1053,605 at 2x; exact arithmetic gives 1052,604 (1x 1053 is quantisation of 526*1919/959).

### Dump tool

`port::measure_image`, `measure_vk_image_internal` and `hash_image` sized staging at width*height*4, but the 960x544
R16G16B16A16 HDR target is 8 B/px: it overran silently at 1x and lost the device at 2x (`vk::DeviceLostError` while
dumping, task-30 B). Staging is now sized from the image's format (`texel_bytes`, `staging_bytes`, task-31).
Remaining limitation (pre-existing): the analysis and hash still read 4 B/px of a 16-bit surface, so the RGB
statistics printed for R16 and R8 surfaces are meaningless. The framehash is unaffected: it is the baseline's own
definition and covers w*h*4 bytes, so 4 B formats hash as before.

### Not done

- **Gamma:** needs a new screen-filter shader plus a Vita3K patch; the user skipped it.
- **Frame generation:** the GXM stream carries no motion vectors, it adds latency, nothing is vendored.
  `--target-fps 30|60|120` exists, and external tools (gamescope, lsfg-vk) work on top without code.
- **Frame skip:** Vita3K has none (its fps-hack is the opposite, vcount 2 -> 1, SceDisplay.cpp:36, covered here by
  `--target-fps`). The guest CPU, not rendering, is the cost, and the game is dt-based; skipping renderer work would
  break GXM sync/notification and render-to-texture contracts.
- **Vsync off:** interacts with our 60 Hz pacing (docs/notes/frame-pacing.md).
- **Stretch and integer scale:** one line each later via `set_stretch_display` / the `pixel_perfect` path.
- **Texture import (HD packs):** a later candidate.

### Known issues

ANOM-072 (coarse race textures at 1x, sharp at 2x; found while checking aniso) and
ANOM-073 (validation-layer errors on a default run, not caused by these options). Both parked.

### Sources

Vita3K gui-qt settings_dialog.cpp:359-369 (the ranges: 0.5-8 in 0.25 steps, aniso 1/2/4/8/16), screen_renderer.cpp:586
(FSR fallback), SceDisplay.cpp:36 (fps_hack): read in the vendored tree for the plan; the ranges were then enforced
and the values checked by running bad values (task-30 C). Prior art: no external source was needed beyond the
emulator's own settings. The 4X MSAA claim was checked with `W2048_TRACE_GXM=1` (task-29, task-30 E).
