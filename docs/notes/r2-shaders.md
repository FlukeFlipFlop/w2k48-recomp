# R2: the shader translator, and every program translated ahead of time

**Status: the translator is integrated and the whole census translates. 10,678 unique GXP
programs - every program carved out of the game's data and executables - go through Vita3K's
own GXP -> SPIR-V translator and come out as SPIR-V, **0 failures, 0 crashes, 0 timeouts, 0
skipped**. The output is written in the layout the runtime's own shader cache uses, and the
runtime's cache-lookup function hands exactly those bytes back (verified through it).**

What is *not* finished, and is the honest remainder of this step: the persistent **pipeline**
cache (the `(program, vertex format, blend/depth)` combinations pre-built at startup with a
`VkPipelineCache`) is only half done, and the review's "Vulkan validation layer is quiet" check
could not be run at all because **no Khronos validation layer is installed on this machine**.

---

## 1. What was integrated

The port stubbed three entry points because R2 had not been done
(`src/renderer/src/shim_emulator.cpp`). They are real now - Vita3K's own implementations,
compiled into the port from its own sources:

| entry point | where it lives | what it does |
|---|---|---|
| `shader::convert_gxp` | `vita3k/shader/src/spirv_recompiler.cpp` (16 sources of the `shader` module) | GXP -> SPIR-V (or GLSL) |
| `shader::usse::get_uniform_buffer_sizes` | `vita3k/shader/src/usse_program_analyzer.cpp` | which SSBOs a program uses |
| `shader::usse::get_attribute_informations` | same | the vertex attribute layout |

Changes, all inside the files this step owns:

* `src/renderer/CMakeLists.txt`: the shader module's 16 sources added to `renderer_port`; two
  include paths it needs (`external/glslang` for `SPIRV/SpvBuilder.h`, `external/SPIRV-Cross` for
  `spirv_glsl.hpp`); `spirv-cross-glsl` added to the link; a `shader-batch` executable.
* `src/renderer/src/shim_emulator.cpp`: the `namespace shader` stubs deleted (the overlay
  stubs stay - they really are the port's own business).
* `src/renderer/src/shader_batch_main.cpp` (new): the batch translator.
* `src/renderer/tools/carve_census.py` (new): the census carver.

The renderer's own call sites are unchanged: `creation.cpp` (program creation) and
`vulkan/pipeline_cache.cpp` (pipeline creation, via `renderer/src/shaders.cpp`) now get the
emulator's implementations instead of a stub that logged once and returned nothing.

## 2. Building and running

```sh
# build (the port is its own CMake project; the root Makefile is not involved)
cmake -S src/renderer -B build/renderer -G Ninja
cmake --build build/renderer -j2 --target shader-batch replay

# carve one file per unique program out of the extracted data + the eboot's own programs
src/renderer/tools/carve_census.py --scan build/game/eboot.elf

# translate the census (four shards, one process each) into the runtime's shader cache
for i in 0 1 2 3; do
  ./build/renderer/shader-batch --dir work/gxp-census --out work/gxp-translated-session \
      --shard $i/4 --features port-session --shader-cache auto --timeout 60 --quiet &
done; wait

# check that the runtime would find them
./build/renderer/shader-batch --dir work/gxp-census --out work/gxp-translated-session \
    --limit 25 --features port-session --shader-cache auto --verify 25 --quiet
```

`shader-batch --help` lists the rest (`--target glsl|both`, `--features port-default|vulkan-max`,
`--isolate/--no-isolate`, `--dump N`).

## 3. The census result

```
instances scanned            44,776 (726 .rcsmaterial/.probes + the eboot's own programs)
unique programs carved       10,678          -> work/gxp-census/<sha256[0:16]>.gxp
translated                   10,678   (7,301 vertex, 3,377 fragment)
failed                            0
crash / timeout                   0 / 0     (each program translated in a forked child)
skipped                           0
SPIR-V written                10,678 files, 424.6 MB
runtime cache lookup verified 25/25         (renderer::load_spirv_shader == the bytes written)
```

The static census in [asset-inventory.md](asset-inventory.md) counts 10,679 unique / 44,777
instances; the one difference is an instance whose `SceGxmProgram.size` field is not a usable
length. The census that produced that number counted it anyway (hashing a 256-byte fallback); this
carver refuses to carve a program whose length field does not fit the data, so it does not appear.
Everything else matches instance for instance.

The reports (`<scratch>/gxp-translated-session/report-{0,1,2,3}.csv`) carry per program: file, sha256,
size, vertex/fragment, uniform-buffer count, max uniform buffer, attribute count, status, reason,
SPIR-V words, milliseconds, and whether the runtime cache was written.

### "Every program translates" is a statement about the runtime's code path

The tool calls the same three entry points the renderer calls, with the same `Hints` Vita3K's own
file-based mode (`convert_gxp_to_glsl_from_filepath`) uses, because a batch has no run-time
knowledge: the attribute list and the sampled texture formats belong to a *draw*, not to a program.
Anything a translation reads out of the hints is therefore a runtime dependency, and the only such
thing the census has is the feature set below.

### The feature set is part of the shader

The Vulkan renderer picks shader variants at startup from the device - shader interlock *or*
subpass input for framebuffer fetch, texture viewport *or* not, memory mapping *or* not - and
`VKState::get_features_mask` is what Vita3K puts in its own shader-cache key. So `--features
port-session` reads the **runtime's** `FeatureState` out of a live session
(`renderer::State::features`, which the device fills in; *not* `port::Session::features`, which the
device never touches) and translates with it. On this machine (NVIDIA GTX 1080, driver 580):

```
support_shader_interlock=0   direct_fragcolor=1        use_texture_viewport=1
enable_memory_mapping=1      support_rgb_attributes=1  support_scaled_attribute_formats=1
features-mask 26             shaders-path <assets>/shaders/PCSA00015/eboot
```

## 4. The output is the runtime's own cache

The point of "ahead of time" is that the runtime *finds* the shader rather than translating it.
`renderer/src/shaders.cpp`'s `load_shader_generic` looks for
`{shaders_path}/{vk13}-{program_sha256}-{inputs_sha256}.spv` before it translates anything, so
`--shader-cache auto` writes exactly that name through the runtime's own
`renderer::get_shader_cache_filename` (CURRENT_VERSION = 13 here) and `--verify N` calls
the runtime's own `renderer::load_spirv_shader` for N sampled programs and checks it returns
precisely those bytes - `25/25` above. That is the whole integration: the census is not a report
*about* the runtime's translation path, it is the cache that path reads.

**Amendment (the shader-cache key fix, "a4" in the maintainer's plan, §8):** the file name used to be
`{vk13}-{program_sha256}.spv`, which cannot name a variant, so the census's files and a real draw's
translation collided - the collision this note's verification could not see because both sides were
producing *some* translation under a name neither could disambiguate. The name now carries a hash of the
translation inputs (target, `maskupdate`, the ten translator-read `FeatureState` flags, and the
stage-relevant half of `shader::Hints`). The consequence for this census is that its files are keyed on
the *batch's* inputs - `default_hints()`, `maskupdate=false` - so a real draw, whose hints carry the
draw's texture formats, will not find them and translates lazily instead (`precompile_shader` cannot
pre-load alongside a variant key; it is no longer given the hints). The census therefore remains a
statement about the translator - 10,678 programs, 0 failures - and, at most, a warm seed for a draw
whose hints happen to equal the batch's defaults, which in practice is none: the files are never
consulted, so they must not be regenerated speculatively. A variant-keyed AOT cache would have to be
recorded from a real run - and `load_shader_generic` already logs the `(program, inputs)` pair of every
translation it makes, which is the cheap way to collect those variants.
See [renderer-port.md](renderer-port.md) "(a4)" for the measurements.

**One line is missing on the port's side** (worker-1 owns `port_state.cpp`, so it is written here
instead of applied): the emulator calls `renderer::State::set_app(title_id, self_name)` when it
starts a game, and that call is what builds `shaders_path`. The port's session never starts an app,
so `shaders_path` is empty and the shader cache would land in the *working directory*. In
`create_session`, after `renderer::init(...)`:

```cpp
/* The emulator names the app when it starts one; without it shaders_path stays empty and the
 * shader cache is written to the working directory. Same title id the cache below is built for. */
session->renderer->set_app("PCSA00015", "eboot");
```

`shader-batch` calls `set_app` itself for the same reason, which is how the path in section 3 is
built and why the verification passes.

## 5. What remains

1. **The pipeline cache.** The review wants the `(program, vertex format, blend/depth)`
   combinations pre-built at startup with a persistent `VkPipelineCache`. Half of it exists: the
   SPIR-V for every program, in the runtime's cache layout. Missing: the combination list - which is
   exactly what worker-1's typed capture produces - and a startup pass that creates those
   `VkGraphicsPipeline`s against a `VkPipelineCache` loaded from disk and saved back. That is one
   new file in the port plus a hook in `replay_main.cpp` (worker-1's), and it needs no new
   translator work.
2. **Validation.** The review's "Vulkan validation layer is quiet" has not been run: the Khronos
   validation layer is **not installed** on this machine (`/usr/share/vulkan/explicit_layer.d`
   holds only Mesa/Intel layers, and fetching it is out of scope by D18). What can be done without
   it, and has not been: create a `VkShaderModule` and a minimal `VkGraphicsPipeline` for a sample
   of the 10,678 programs on the real device - which is what actually validates SPIR-V in practice -
   plus a structural module check. On a machine with the layer, this tool is also where it should be
   enabled (`VK_LAYER_KHRONOS_validation` + a debug-utils messenger), so the check is "quiet"
   wherever the layer exists.
3. The 424 MB of SPIR-V is a build artefact for now (`<scratch>/`), and after the key fix the copy in the
   runtime's cache layout is only a warm seed for default-hint draws (see the amendment in section 4);
   do not regenerate it speculatively.
