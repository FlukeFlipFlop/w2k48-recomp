// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors
// Parts derived from Vita3K (https://github.com/Vita3K/Vita3K), GPL-2.0-or-later.

/* The replay tool (PLAN step 7, serial step 2).
 *
 * It loads a capture - guest memory blocks plus the renderer command stream, see
 * include/port/capture.h - into the port's flat guest region and feeds the commands to the ported
 * renderer the way the emulator's renderer thread receives them: each list goes on the renderer's
 * command queue and the renderer's own batch loop consumes it. No guest code, no kernel, no
 * emulator GUI, no translated game.
 *
 * The tool owns the frame's resources. A capture describes them symbolically (`CreateContext #0`,
 * `CreateRenderTarget #3`, ...), because the host pointers the GXM layer had put in the payloads
 * cannot mean anything in this process: the tool constructs the context, the render targets, the
 * surfaces, the screen filter and the display frame info itself, and rewrites each command's
 * payload to point at what it owns before submitting it.
 *
 * Modes:
 *
 *   replay --assets <Vita3K bin dir>              bring the session up (flat memory + Vulkan
 *                                                renderer) and report what came up
 *   replay --assets <dir> --capture <file>        load the capture, load its blocks, replay its
 *                                                commands against the renderer
 *   replay --assets <dir> --selftest <file>       write a small synthetic capture, read it back and
 *                                                replay it: the format and the submit path, with no
 *                                                game run needed
 *
 * Options: --verbose prints one line per command with its status, --drain-ms sets how long each
 * command's drain may wait for the batch loop, --window shows the SDL window.
 *
 * What a capture cannot do yet: produce pixels. A draw needs a translated shader program, and the
 * shader translator is R2 in the review's table (see src/shim_emulator.cpp): the Draw commands do
 * reach the shader path and the stub reports what is missing. The capture, the resource binding and
 * the command path are the parts that had to exist first.
 */

#include <port/capture.h>
#include <port/commands.h>
#include <port/measure.h>
#include <port/renderer_port.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <exception>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using port::measure_image;
using port::current_colour_image;
using port::dump_colour_target;
using RenderedSurface = port::Resources::RenderedSurface;

#define XXH_INLINE_ALL
#include <xxhash.h>

#include <display/state.h>
#include <gxm/functions.h>
#include <mem/functions.h>
#include <mem/state.h>
#include <renderer/commands.h>
#include <renderer/functions.h>
#include <renderer/gxm_types.h>
#include <renderer/state.h>
#include <renderer/types.h>
#include <renderer/vulkan/state.h>
#include <renderer/vulkan/types.h>
#include <vkutil/vkutil.h>

#include <port_trace.h>

namespace {

/* What the executor asks about a guest address in a replay: does the capture carry that page? A live
 * run answers "yes" to everything, because it has the whole guest region (`port::Readable`). */
bool capture_readable(void *context, std::uint32_t address) {
    const auto *const capture = static_cast<const port::Capture *>(context);
    const std::uint32_t page = address & 0xFFFFF000u;
    return std::any_of(capture->blocks.begin(), capture->blocks.end(),
                       [page](const port::MemoryBlock &block) {
                           return (block.address & 0xFFFFF000u) == page;
                       });
}

struct ReplayResult {
    std::size_t commands = 0;
    std::size_t skipped = 0;
    std::size_t ok = 0;
    std::size_t failed = 0;
    std::size_t pending = 0;
    /* Commands whose typed payload could not be rebuilt (a resource the capture does not
     * describe: created before the captured frame, so it has no id). */
    std::size_t unbound = 0;
    /* Commands that need the translated program (see needs_program_object): reported, not failures. */
    std::size_t needs_program = 0;
    /* Commands that ran and whose handler reported no result (most state commands). */
    std::size_t silent = 0;
    /* Commands of the stream a stopped run never reached. */
    std::size_t not_replayed = 0;
    /* Frames the tool presented (render_frame + swap_window at each `should_display`). */
    std::size_t frames = 0;
    /* Commands the run actually reached, for a stream replayed only up to a frame. */
    std::size_t replayed = 0;
    /* The run stopped because the renderer's command queue could not drain (ANOM-017), not because
     * the stream ended: the counts above then describe a prefix, and the caller says so. */
    bool aborted = false;
};

void usage(const char *name) {
    std::fprintf(stderr,
                 "usage: %s --assets <Vita3K bin dir> [--capture <file> | --selftest <file>]\n"
                 "          [--window] [--frames N] [--drain-ms N] [--verbose] [--dump-frame <ppm>]\n"
                 "          [--until-frame N] [--scan-frames [--scan-stride N]]\n"
                 "          [--probe-clear] [--inspect-draws [N]] [--inspect-skip N]\n",
                 name);
}





/* The context owns a thread that waits on GPU requests (`VKContext::gpu_request_wait_thread`, started
 * when memory mapping is enabled) and `~VKContext` joins it; the thread only returns once the
 * request queue is aborted, which the emulator does on shutdown and a replay has to do itself before
 * its contexts are destroyed. */
void abort_renderer_threads(port::Session &session) {
    if (auto *const vk = dynamic_cast<renderer::vulkan::VKState *>(session.renderer.get())) {
        vk->request_queue.abort();
    }
}


/* The inputs a draw consumes, read out of the capture's own payloads as the commands are replayed.
 *
 * The renderer's record cannot be used for this: the Vulkan draw path nulls each vertex stream once
 * it has bound it (`vulkan/scene.cpp`), and what it keeps for the textures and the uniform buffers
 * are descriptor sets and ring-buffer offsets, not the values the game set. A draw that produces
 * nothing is a question of *which input is empty*, and the payloads say.
 *
 * Payload layouts are the emulator's own argument order (the `COMMAND_SET_STATE` handlers in
 * `renderer/src/state_set.cpp` pop in reverse, `CommandHelper::push` packs them consecutively with
 * no padding): u16 state, then each argument in push order. */
struct DrawInputs {
    struct Stream {
        bool set = false;
        std::uint32_t address = 0;
        std::uint64_t length = 0;
    };
    struct Uniform {
        bool vertex = false;
        int block = 0;
        std::uint32_t size = 0;
        std::uint32_t address = 0;
    };
    struct Texture {
        bool set = false;
        std::uint32_t index = 0;
        std::uint32_t words[4]{};
    };

    std::array<Stream, SCE_GXM_MAX_VERTEX_STREAMS> streams{};
    std::array<Texture, SCE_GXM_MAX_TEXTURE_UNITS> textures{};
    std::vector<Uniform> uniforms;

    /* The state a draw reads is whatever the commands since the previous draw left behind, so this
     * accumulates until the draw and is cleared by it. */
    void clear() {
        streams.fill(Stream{});
        textures.fill(Texture{});
        uniforms.clear();
    }

    void observe(const port::CommandRecord &record) {
        const auto *const data = record.data.data();
        switch (static_cast<renderer::GXMState>(port::read_u32(data) & 0xFFFFu)) {
        case renderer::GXMState::VertexStream: {
            const std::uint32_t address = port::read_u32(data + 2);
            const std::uint64_t index = port::read_u64(data + 6);
            if (index < streams.size()) {
                streams[index] = Stream{ true, address, port::read_u64(data + 14) };
            }
            break;
        }
        case renderer::GXMState::Texture: {
            const std::uint32_t index = port::read_u32(data + 2);
            if (index < textures.size()) {
                Texture &texture = textures[index];
                texture.set = true;
                texture.index = index;
                std::memcpy(texture.words, data + 6, sizeof texture.words);
                break;
            }
            break;
        }
        case renderer::GXMState::UniformBuffer: {
            Uniform uniform;
            uniform.address = port::read_u32(data + 2);
            uniform.vertex = data[6] != 0;
            uniform.block = static_cast<int>(port::read_u32(data + 7));
            uniform.size = port::read_u32(data + 11);
            uniforms.push_back(uniform);
            break;
        }
        default:
            break;
        }
    }

    /* Prints the inputs and, for each one that has data behind it, what that data looks like in the
     * guest region: an input that is set but points at zeros is a capture gap, an input that is not
     * set at all is the game's own state. */
    void print(const port::Session &session, const port::CommandRecord &draw) const {
        const auto *const data = draw.data.data();
        std::printf("replay: draw input: prim %u index type %u indices 0x%08x count %u instances %u\n",
                    port::read_u32(data), port::read_u32(data + 4), port::read_u32(data + 8),
                    port::read_u32(data + 12), port::read_u32(data + 16));

        for (std::size_t i = 0; i < streams.size(); i++) {
            const Stream &stream = streams[i];
            if (!stream.set && stream.address == 0) {
                continue;
            }
            std::printf("replay: draw input: stream %zu 0x%08x + %llu bytes\n", i, stream.address,
                        static_cast<unsigned long long>(stream.length));
            print_words(session, stream.address, "stream");
        }

        for (const Uniform &uniform : uniforms) {
            std::printf("replay: draw input: %s uniform block %d size %u at 0x%08x\n",
                        uniform.vertex ? "vertex" : "fragment", uniform.block, uniform.size,
                        uniform.address);
            print_words(session, uniform.address, "uniform");
        }

        for (const Texture &texture : textures) {
            if (!texture.set) {
                continue;
            }
            SceGxmTexture gxm{};
            std::memcpy(&gxm, texture.words, sizeof gxm);
            const std::uint32_t address = gxm.data_addr << 2;
            const std::uint32_t size = gxm::get_stride_in_bytes(gxm) * gxm::get_height(gxm);
            std::printf("replay: draw input: texture %u %ux%u base format %u type %u, data 0x%08x "
                        "(%u bytes), palette 0x%08x\n",
                        texture.index, gxm::get_width(gxm), gxm::get_height(gxm),
                        static_cast<unsigned>(gxm.base_format), static_cast<unsigned>(gxm.type),
                        address, size, gxm.palette_addr << 2);
            print_words(session, address, "texture");
            print_texture_content(session, address, size, texture.index);
        }
    }

private:
    /* Whether a sampled texture holds anything. A draw that samples an all-zero surface produces a
     * single flat colour, which is exactly the symptom ANOM-018 is chasing, and the four words
     * `print_words` shows cannot tell "uniform" from "eight zero words at the start of real data".
     * This samples the whole surface: distinct byte values, the most common one, and its share. */
    static void print_texture_content(const port::Session &session, std::uint32_t address,
                                      std::uint32_t size, unsigned index) {
        const MemState &mem = session.memory->state();
        if (address == 0 || !is_valid_addr(mem, address) || size == 0) {
            return;
        }
        if (size > (64u << 20)) {
            size = 64u << 20;
        }
        const std::uint8_t *const bytes = Ptr<const std::uint8_t>(address).get(mem);
        if (bytes == nullptr) {
            return;
        }
        std::uint32_t counts[256] = {};
        std::uint64_t total = 0;
        std::uint8_t most = 0;
        for (std::uint32_t offset = 0; offset < size; offset++) {
            const std::uint8_t value = bytes[offset];
            if (counts[value]++ == 0) {
                total++;
            }
            if (counts[value] > counts[most]) {
                most = value;
            }
        }
        std::printf("replay: draw input:   texture %u content: %llu distinct byte value(s), "
                    "most common 0x%02x in %.1f%% of %u byte(s)%s\n",
                    index, static_cast<unsigned long long>(total), most,
                    100.0 * counts[most] / size, size,
                    total == 1 ? "  <- uniform: sampling this cannot produce an image" : "");
    }

    /* The first words at an address, as hex and as floats: enough to tell real data from zeros, which
     * is what "the draw produced nothing" usually comes down to. */
    static void print_words(const port::Session &session, std::uint32_t address, const char *what) {
        const MemState &mem = session.memory->state();
        if (address == 0 || !is_valid_addr(mem, address)) {
            std::printf("replay: draw input:   %s memory 0x%08x is not in the guest region\n", what,
                        address);
            return;
        }
        const auto *const words = reinterpret_cast<const std::uint32_t *>(mem.memory.get() + address);
        std::printf("replay: draw input:   %s data: %08x %08x %08x %08x (as floats:", what, words[0],
                    words[1], words[2], words[3]);
        for (int i = 0; i < 4; i++) {
            float value = 0.0f;
            std::memcpy(&value, &words[i], sizeof value);
            std::printf(" %g", static_cast<double>(value));
        }
        std::printf(")\n");
    }
};

/* Prints the state a draw needs, from the renderer's own context: when a frame renders nothing, the
 * question is always which of these is empty. */
void inspect_draw(port::Session &session, renderer::Context *context) {
    auto *const vk = dynamic_cast<renderer::vulkan::VKContext *>(context);
    if (vk == nullptr) {
        std::printf("replay: draw state: not a Vulkan context\n");
        return;
    }
    const renderer::GxmRecordState &record = vk->record;
    std::printf("replay: draw state: viewport x%.0f y%.0f w%.0f h%.0f z[%.2f..%.2f], scissor %dx%d+%d+%d\n",
                vk->viewport.x, vk->viewport.y, vk->viewport.width, vk->viewport.height,
                vk->viewport.minDepth, vk->viewport.maxDepth, vk->scissor.extent.width,
                vk->scissor.extent.height, vk->scissor.offset.x, vk->scissor.offset.y);
    std::printf("replay: draw state: region clip (%d,%d)-(%d,%d) mode %d, cull %d, front polygon "
                "mode %d, front depth func %d write %d, in_renderpass %d\n",
                record.region_clip_min.x, record.region_clip_min.y, record.region_clip_max.x,
                record.region_clip_max.y, static_cast<int>(record.region_clip_mode),
                static_cast<int>(record.cull_mode), static_cast<int>(record.front_polygon_mode),
                static_cast<int>(record.front_depth_func),
                static_cast<int>(record.front_depth_write_mode), vk->in_renderpass);
    std::printf("replay: draw state: colour surface 0x%08x %ux%u stride %u format %d, depth surface "
                "0x%08x\n",
                record.color_surface.data.address(), record.color_surface.width,
                record.color_surface.height, record.color_surface.strideInPixels,
                static_cast<int>(record.color_surface.colorFormat),
                record.depth_stencil_surface.depth_data.address());
    std::printf("replay: draw state: fragment program 0x%08x (data %d), vertex program 0x%08x (data %d), "
                "programs ready %d/%d\n",
                record.fragment_program.address(), record.fragment_program ? 1 : 0,
                record.vertex_program.address(), record.vertex_program ? 1 : 0,
                vk->current_pipeline ? 1 : 0, vk->in_renderpass ? 1 : 0);
    for (std::size_t index = 0; index < record.vertex_streams.size(); index++) {
        const renderer::GXMStreamInfo &stream = record.vertex_streams[index];
        if (stream.data.address() != 0 || stream.size != 0) {
            std::printf("replay: draw state: stream %zu = 0x%08x + %zu bytes\n", index,
                        stream.data.address(), stream.size);
        }
    }
    int bound_frag_textures = 0;
    for (const vk::DescriptorImageInfo &info : vk->fragment_textures) {
        if (info.imageView != nullptr) {
            bound_frag_textures++;
        }
    }
    int bound_vert_textures = 0;
    for (const vk::DescriptorImageInfo &info : vk->vertex_textures) {
        if (info.imageView != nullptr) {
            bound_vert_textures++;
        }
    }
    std::printf("replay: draw state: textures bound: %d fragment, %d vertex\n", bound_frag_textures,
                bound_vert_textures);
    if (const auto *const vertex_program = vk->record.vertex_program.get(session.memory->state())) {
        const renderer::VertexProgram *const data = vertex_program->renderer_data.get();
        std::printf("replay: draw state: vertex program has %zu attributes and %zu streams, %zu "
                    "attribute_infos from the translator\n",
                    vertex_program->attributes.size(), vertex_program->streams.size(),
                    data != nullptr ? data->attribute_infos.size() : 0);
        for (std::size_t i = 0; i < vertex_program->attributes.size() && i < 4; i++) {
            const SceGxmVertexAttribute &attribute = vertex_program->attributes[i];
            std::printf("replay: draw state:   attribute %zu: stream %u offset %u format %u components "
                        "%u reg %u\n",
                        i, attribute.streamIndex, attribute.offset,
                        static_cast<unsigned>(attribute.format), attribute.componentCount,
                        attribute.regIndex);
        }
        for (std::size_t i = 0; i < vertex_program->streams.size() && i < 4; i++) {
            std::printf("replay: draw state:   stream %zu: stride %u\n", i,
                        vertex_program->streams[i].stride);
        }
    }
    if (vk->render_target != nullptr) {
        auto *const rt = reinterpret_cast<renderer::vulkan::VKRenderTarget *>(vk->render_target);
        std::printf("replay: draw state: render target %ux%u, current colour image %ux%u, framebuffer %d\n",
                    rt->width, rt->height,
                    vk->current_color_base_image != nullptr ? vk->current_color_base_image->width : 0,
                    vk->current_color_base_image != nullptr ? vk->current_color_base_image->height : 0,
                    vk->current_framebuffer != nullptr ? 1 : 0);
    }
}

/* Reads the display frame's surface out of guest memory: with memory mapping enabled the renderer
 * copies what it rendered back into the guest surface, so this is the frame as the game would hand
 * it to the display - a different (and more end-to-end) source than the renderer's own image. */
bool dump_display_surface(port::Session &session, const std::string &path, std::string &report) {
    DisplayFrameInfo info;
    {
        std::lock_guard<std::mutex> guard(session.display->display_info_mutex);
        info = session.display->next_rendered_frame;
    }
    if (!info.base || info.image_size.x <= 0 || info.image_size.y <= 0) {
        report = "no display frame";
        return false;
    }
    const std::uint32_t width = static_cast<std::uint32_t>(info.image_size.x);
    const std::uint32_t height = static_cast<std::uint32_t>(info.image_size.y);
    const auto *const base = static_cast<const std::uint8_t *>(info.base.get(session.memory->state()));
    if (base == nullptr) {
        report = "the display surface is not in guest memory";
        return false;
    }
    std::size_t non_black = 0;
    std::uint64_t sum[3] = { 0, 0, 0 };
    std::uint8_t high[3] = { 0, 0, 0 };
    for (std::uint32_t y = 0; y < height; y++) {
        const std::uint8_t *const row = base + static_cast<std::size_t>(y) * info.pitch;
        for (std::uint32_t x = 0; x < width; x++) {
            const std::uint8_t *const pixel = row + static_cast<std::size_t>(x) * 4;
            bool lit = false;
            for (int channel = 0; channel < 3; channel++) {
                sum[channel] += pixel[channel];
                high[channel] = std::max(high[channel], pixel[channel]);
                lit = lit || pixel[channel] > 8;
            }
            non_black += lit ? 1 : 0;
        }
    }
    std::FILE *file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
        report = "cannot write " + path;
        return false;
    }
    std::fprintf(file, "P6\n%u %u\n255\n", width, height);
    for (std::uint32_t y = 0; y < height; y++) {
        const std::uint8_t *const row = base + static_cast<std::size_t>(y) * info.pitch;
        for (std::uint32_t x = 0; x < width; x++) {
            std::fwrite(row + static_cast<std::size_t>(x) * 4, 1, 3, file);
        }
    }
    std::fclose(file);
    const double total = static_cast<double>(width) * height;
    char summary[512];
    std::snprintf(summary, sizeof summary,
                  "%ux%u (pitch %u), %.2f%% of pixels non-black, mean RGB %.1f/%.1f/%.1f, max %u/%u/%u",
                  width, height, info.pitch, 100.0 * static_cast<double>(non_black) / total,
                  sum[0] / total, sum[1] / total, sum[2] / total, high[0], high[1], high[2]);
    report = summary;
    return true;
}

/* Reports every colour surface the frame rendered into, reading each one out of guest memory (with
 * memory mapping enabled the renderer copies its GPU result back there). This is the diagnostic that
 * says *where* a frame's content is - or that there is none anywhere. */
void report_color_surfaces(port::Session &session, const port::Resources &resources, const std::string &prefix) {
    MemState &mem = session.memory->state();
    std::size_t index = 0;
    for (const SceGxmColorSurface &surface : resources.color_surfaces) {
        const std::uint32_t width = surface.width;
        const std::uint32_t height = surface.height;
        const auto *const base = static_cast<const std::uint8_t *>(surface.data.get(mem));
        if (base == nullptr || width == 0 || height == 0) {
            continue;
        }
        std::size_t non_black = 0;
        std::uint64_t sum[3] = { 0, 0, 0 };
        const std::size_t pitch = static_cast<std::size_t>(surface.strideInPixels) * 4;
        for (std::uint32_t y = 0; y < height; y++) {
            const std::uint8_t *const row = base + y * pitch;
            for (std::uint32_t x = 0; x < width; x++) {
                const std::uint8_t *const pixel = row + static_cast<std::size_t>(x) * 4;
                bool lit = false;
                for (int channel = 0; channel < 3; channel++) {
                    sum[channel] += pixel[channel];
                    lit = lit || pixel[channel] > 8;
                }
                non_black += lit ? 1 : 0;
            }
        }
        const double total = static_cast<double>(width) * height;
        std::printf("replay: surface %zu: guest 0x%08x %ux%u (pitch %u), %.2f%% non-black, mean "
                    "%.1f/%.1f/%.1f\n",
                    index, surface.data.address(), width, height, surface.strideInPixels,
                    100.0 * static_cast<double>(non_black) / total, sum[0] / total, sum[1] / total,
                    sum[2] / total);
        index++;
    }
    std::printf("replay: %zu colour surface(s) read back\n", index);
}

/* Presents the frame the way the emulator's render loop does.
 *
 * Why not through the frame's own NewFrame command: that command carries no display frame info (the
 * game's first frame pushes none), and driving it with a synthesised one reaches
 * `vulkan::new_frame`'s deferred-destruction path, which faults in this session. The display state
 * is what the screen renderer reads, so the tool fills it directly - the same `render_frame` +
 * `swap_window` pair the emulator's loop runs after every batch - using the colour surface the frame
 * drew into as the display frame. That is also what makes the scene's command buffer get submitted
 * at all: without a display frame `render_frame` returns before it does. */


/* Turns captured records into the command chain the renderer consumes, one command at a time.
 *
 * One at a time because the payloads are bound *in order*: a SetContext can only point at the
 * render target a preceding CreateRenderTarget has created. Each command is submitted as its own
 * list and the renderer's own batch loop drains it (the same `submit_command_list` +
 * `process_batches` pair the emulator's renderer thread runs), so by the time the next command is
 * built, everything before it has executed. */
ReplayResult submit_capture(port::Session &session, const port::Capture &capture, int frames,
                            const std::vector<int> &skip_opcodes, int drain_ms, bool verbose,
                            const std::string &dump_path, std::string &dump_report, int until_frame,
                            bool scan_frames, int scan_stride, bool probe_clear, int inspect_draws,
                            int inspect_skip) {
    const auto skip = [&skip_opcodes](std::uint8_t opcode) {
        return std::find(skip_opcodes.begin(), skip_opcodes.end(), static_cast<int>(opcode)) !=
               skip_opcodes.end();
    };
    ReplayResult result;
    if (capture.commands.empty()) {
        return result;
    }

    renderer::State &renderer = *session.renderer;
    /* Statuses no handler can write, so that what the tool decided is distinguishable from what the
     * renderer reported: most state commands complete without a result, and two kinds of command
     * are not run at all. */
    constexpr int kNoResult = 0x7F5E;
    constexpr int kNeedsProgram = 0x7F5F;
    constexpr int kUnbound = 0x7F5D;
    constexpr int kNotReplayed = 0x7F5C;
    /* Whether a program state has been applied to the context: the draws and the uniform buffer
     * states after it need one. */
    bool fragment_ready = false;
    bool vertex_ready = false;
    std::size_t frames_presented = 0;
    int frames_seen = 0;
    /* Which draws to inspect: `--inspect-draws N` inspects N of them, `--inspect-skip M` starts at
     * the (M+1)th. The first draws of a frame are not representative - a frame opens with a quad
     * that binds no texture at all - so the selector has to be able to reach the ones that do. */
    int draws_seen = 0;
    int draws_inspected = 0;
    DrawInputs draw_inputs;
    /* How many of the stream's commands this run actually reached (a run can stop at a frame). */
    std::size_t replayed_commands = 0;
    std::vector<int> statuses(capture.commands.size(), kNoResult);
    const bool timing = std::getenv("W2048_REPLAY_TIMING") != nullptr;
    std::array<long long, 32> timing_total_us{};
    std::array<int, 32> timing_calls{};
    port::Resources resources;
    port_trace::set_frame(capture.frame);

    const auto loop_started = std::chrono::steady_clock::now();
    for (std::size_t index = 0; index < capture.commands.size(); index++) {
        const auto iteration_started = std::chrono::steady_clock::now();
        const auto since_loop = std::chrono::duration<double>(
            iteration_started - loop_started).count();
        const port::CommandRecord &record = capture.commands[index];
        result.commands++;
        replayed_commands = index + 1;
        /* A typed command is part of the resource dictionary: skipping one would misnumber every
         * later id, so they are always replayed. */
        const bool can_skip = record.kind == static_cast<std::uint8_t>(port::TypedKind::Raw)
            || record.kind == static_cast<std::uint8_t>(port::TypedKind::DrawStreams)
            || record.kind == static_cast<std::uint8_t>(port::TypedKind::UniformBlockBytes);
        if (can_skip && skip(record.opcode)) {
            statuses[index] = renderer::CommandErrorCodeNone;
            result.skipped++;
            continue;
        }
        /* A command that reads the translated program: build it if this is the program state, and
         * report (rather than crash) if the frame does not contain what is needed. */
        std::string program_why;
        if (record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::SetState)
            && port::state_id(record) == static_cast<std::uint16_t>(renderer::GXMState::Program)) {
            if (!port::prepare_program_object(session, capture_readable, const_cast<port::Capture *>(&capture), record,
                                              fragment_ready, vertex_ready, program_why)) {
                std::printf("replay: command %zu (opcode %u) skipped: %s\n", index, record.opcode,
                            program_why.c_str());
                statuses[index] = kNeedsProgram;
                continue;
            }
        } else if (!fragment_ready || !vertex_ready) {
            const bool needs_program =
                record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::Draw)
                || (record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::SetState)
                    && port::state_id(record) == static_cast<std::uint16_t>(renderer::GXMState::UniformBuffer));
            if (needs_program) {
                std::printf("replay: command %zu (opcode %u) skipped: the program state it needs was "
                            "not applied\n",
                            index, record.opcode);
                statuses[index] = kNeedsProgram;
                continue;
            }
        }

        const bool is_frame = record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::NewFrame);
        if (std::getenv("W2048_TRACE_LOOP") != nullptr) {
            std::fprintf(stderr, "loop: %zu op %u submit\n", index, static_cast<unsigned>(record.opcode));
            std::fflush(stderr);
        }
        /* This thread is both the producer and the consumer of the renderer's command queue (30
         * lists, set by the context creation because the emulator has a separate render thread), so
         * a list that never becomes ready fills it and the next `submit_command_list` blocks inside
         * `Queue::push` with nothing left to drain it - a hang with no output at all (ANOM-017).
         * Report that instead of hitting it. */
        if (renderer.command_buffer_queue.size() >= 30) {
            std::printf("replay: the renderer's command queue is full (30 lists) before command %zu "
                        "(op %u); the head list is not ready, so nothing will drain it\n",
                        index, static_cast<unsigned>(record.opcode));
            result.aborted = true;
            break;
        }
        /* Per-opcode wall time. The interesting number is not the total (a capture takes as long as
         * it takes) but *which* opcode owns it: a replay pass runs at about a second a command and
         * only sixteen opcodes are in play, so one of them is the whole cost. */
        const auto submit_started = std::chrono::steady_clock::now();
        const port::SubmitResult submitted =
            port::submit_record(session, resources, record, drain_ms, kNoResult);
        if (timing) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - submit_started);
            timing_total_us[record.opcode] += elapsed.count();
            timing_calls[record.opcode]++;
            /* A command that takes a noticeable slice of a second is named individually: the
             * per-opcode average hides a single 100-second command among 500 cheap ones. */
            const double this_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - iteration_started).count();
            if (this_ms >= 200.0) {
                std::printf("replay: timing command %zu op %u kind %u took %.0f ms (t=%.1fs)\n", index,
                            static_cast<unsigned>(record.opcode),
                            static_cast<unsigned>(record.kind), this_ms, since_loop);
            }
            if (timing_calls[record.opcode] % 16 == 0) {
                const double iteration_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - iteration_started).count();
                std::printf("replay: timing op %u: %d calls, %.1f ms each (this one %.1f ms, t=%.1fs)\n",
                            record.opcode, timing_calls[record.opcode],
                            static_cast<double>(timing_total_us[record.opcode]) / timing_calls[record.opcode] / 1000.0,
                            iteration_ms, since_loop);
            }
        }
        if (!submitted.ran) {
            std::printf("replay: command %zu (opcode %u) skipped: %s\n", index, record.opcode,
                        submitted.why.c_str());
            statuses[index] = kUnbound;
            continue;
        }
        statuses[index] = submitted.status;
        (void)is_frame;
        if (std::getenv("W2048_TRACE_LOOP") != nullptr) {
            std::fprintf(stderr, "loop: %zu op %u done\n", index, static_cast<unsigned>(record.opcode));
            std::fflush(stderr);
        }

        /* The draw's inputs, read from the payloads as they go by (see DrawInputs): the state of a
         * draw is whatever the commands since the previous one set, so it is accumulated here and
         * printed - then cleared - at each draw the selector asks for. */
        const bool is_draw = record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::Draw);
        if (inspect_draws > 0) {
            if (record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::SetState)) {
                draw_inputs.observe(record);
            } else if (is_draw) {
                draws_seen++;
                if (draws_seen > inspect_skip && draws_inspected < inspect_draws) {
                    draws_inspected++;
                    draw_inputs.print(session, record);
                    inspect_draw(session, resources.context(0));
                    /* The image as it stands right now: if a draw's result is there now and gone at
                     * the end of the frame, something after the draw (a clear, a new image for the
                     * same surface) is what removes it, not the draw. */
                    std::string draw_report;
                    if (measure_image(session, current_colour_image(resources.context(0)), "",
                                      draw_report)) {
                        std::printf("replay: draw result: %s\n", draw_report.c_str());
                    }
                }
                draw_inputs.clear();
            }
        }

        /* The context only exists once its create command has run, and the emulator's GXM module is
         * what gives it a command allocator; the port stands in for that module. */

        /* The emulator's render thread does this once `process_batches` reports a frame: the NewFrame
         * command sets `should_display`, `render_frame` records the screen pass and `swap_window`
         * presents it. Without it nothing the frame drew reaches the swapchain.
         *
         * A stream of frames also ends a frame here even when nothing asks to display (the game's
         * first frames carry no display frame info): with --scan-frames each frame is presented and
         * its colour target measured, which is how the first frame with content is found - in one
         * replay instead of one per frame. */
        const bool is_frame_end = renderer.should_display
            || record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::NewFrame);
        if (is_frame_end) {
            frames_seen++;
            /* The same numbering the emulator's recorder uses: `capture.frame` is the guest frame the
             * stream starts at, so the frame in progress after `frames_seen` boundaries is
             * `capture.frame + frames_seen`. The digest lines carry it, which is what makes the two
             * sides' logs comparable per frame. */
            port_trace::set_frame(capture.frame + static_cast<std::uint32_t>(frames_seen));
            if (std::getenv("W2048_TRACE_DRAW") != nullptr) {
                /* The same marker the emulator's recorder prints at a frame boundary, on the same
                 * stream as the draw trace, so the two A/B traces align by frame and not by line
                 * number (the log lines and the trace lines reach a redirected file through different
                 * buffers, so a line-number cut drifts). */
                port_trace::emit("port-trace: frame %u closed\n", capture.frame + static_cast<std::uint32_t>(frames_seen) - 1);
            }
            /* The frame the emulator would call this one: the capture header says which guest frame
             * its stream starts at, so the two sides' dumps carry the same name for the same frame. */
            const std::uint32_t guest_frame = capture.frame + frames_seen - 1;
            const bool wanted = until_frame <= 0 || frames_seen <= until_frame;
            const bool scanned = scan_frames && frames_seen % scan_stride == 0;
            /* Every frame is flushed and presented, not only the ones asked about: the emulator's
             * render thread does this for every frame, and the renderer's per-frame state (the
             * surface cache's image rotation and `frame_timestamp`, the fences) depends on it. A
             * replay that presented only every Nth frame reused one image for N frames and the draws
             * accumulated in it, which is not what the game rendered. */
            if (wanted) {
                port::flush_scene(session, resources.context(0));
                std::string present_report;
                port::present_frame(session, resources, present_report);
                frames_presented++;
                if (scanned) {
                    /* Every image this frame rendered into, not just the last: a frame's scenes each
                     * have their own. */
                    std::size_t index = 0;
                    for (const RenderedSurface &rendered : resources.frame_images) {
                        const vkutil::Image *const image = rendered.image;
                        std::string image_report;
                        /* With --dump-frame, each image also lands as <path>.imageN.ppm: a frame's
                         * content is not always in its last image, so looking at them one by one is
                         * how "the first pixels" get seen rather than only counted. */
                        char address[16];
                        std::snprintf(address, sizeof address, "%08x", rendered.address);
                        /* Same naming as the recorder's reference dump (`<prefix>.frame<F>.surf<addr>.ppm`),
                         * so the two sides can be compared file by file. */
                        const std::string image_path = dump_path.empty()
                            ? std::string()
                            : dump_path + ".frame" + std::to_string(guest_frame) + ".surf" + address
                                + ".ppm";
                        if (measure_image(session, image, image_path, image_report)) {
                            std::printf("replay: frame %u image %zu (surface 0x%08x): %s\n", guest_frame,
                                        index, rendered.address, image_report.c_str());
                        }
                        index++;
                    }
                    std::string target_report;
                    const std::string path = dump_path.empty() ? std::string() : dump_path + ".frame";
                    if (dump_colour_target(session, resources.context(0), path, target_report)) {
                        std::printf("replay: frame %u: %s\n", guest_frame, target_report.c_str());
                    } else {
                        std::printf("replay: frame %u: no colour target (%s)\n", guest_frame,
                                    target_report.c_str());
                    }
                }
                /* The list belongs to the frame that just ended, measured or not. */
                resources.frame_images.clear();
            }
            renderer.should_display = false;
        }
        if (until_frame > 0 && frames_seen >= until_frame) {
            std::printf("replay: stopping after frame %d (of the stream)\n", frames_seen);
            break;
        }

        if (verbose) {
            std::printf("replay:   %3zu op=%-2u kind=%u status=%d%s\n", index, record.opcode, record.kind,
                        statuses[index],
                        statuses[index] == kNoResult      ? "  (handler reported nothing)"
                        : statuses[index] == kNeedsProgram ? "  (skipped: needs the program object)"
                        : statuses[index] == kUnbound    ? "  (skipped: unbound)"
                        : statuses[index] >= 0           ? ""
                                                         : "  <-- not successful");
        }
    }

    std::string present_report;
    if (!dump_path.empty()) {
        /* Before the display path runs: says whether the draws themselves put anything into the
         * image, independently of what presenting does to it. */
        std::string before_report;
        if (dump_colour_target(session, resources.context(0), dump_path + ".before.ppm", before_report,
                               probe_clear)) {
            std::printf("replay: colour target before present: %s\n", before_report.c_str());
        } else {
            std::printf("replay: colour target before present: none (%s)\n", before_report.c_str());
        }
        port::present_frame(session, resources, present_report);
        result.frames = frames_presented + (present_report == "presented" ? 1 : 0);
    }
    if (!dump_path.empty()) {
        report_color_surfaces(session, resources, dump_path);
        std::string display_report;
        const std::string display_path = dump_path + ".display.ppm";
        if (dump_display_surface(session, display_path, display_report)) {
            std::printf("replay: wrote %s (display surface: %s)\n", display_path.c_str(),
                        display_report.c_str());
        } else {
            std::printf("replay: no display surface image: %s\n", display_report.c_str());
        }
        if (dump_colour_target(session, resources.context(0), dump_path, dump_report)) {
            std::printf("replay: wrote %s (%s)\n", dump_path.c_str(), dump_report.c_str());
        } else {
            std::printf("replay: no image written: %s\n", dump_report.c_str());
        }
    }
    /* Before the resources go: the contexts own GPU wait threads that only return once the request
     * queue is aborted, and destroying a context joins them. */
    abort_renderer_threads(session);
    for (std::size_t untouched = replayed_commands; untouched < statuses.size(); untouched++) {
        statuses[untouched] = kNotReplayed;
    }
    for (int status : statuses) {
        /* The handlers report their result the emulator's way (renderer/commands.h): nothing at all
         * leaves `Pending`, `complete_command` writes either the handler's bool or the
         * CommandErrorCode it chose, and only the negative codes are failures. */
        if (status == kNotReplayed) {
            result.not_replayed++;
        } else if (status == kNeedsProgram) {
            result.needs_program++;
        } else if (status == kUnbound) {
            result.unbound++;
        } else if (status == kNoResult) {
            /* Processed, and the handler had nothing to report - the normal case for most state
             * commands. */
            result.silent++;
        } else if (status >= 0) {
            result.ok++;
        } else if (status == renderer::CommandErrorCodePending) {
            result.pending++;
        } else {
            result.failed++;
        }
    }
    return result;
}

int load_blocks(port::Session &session, const port::Capture &capture) {
    int loaded = 0;
    for (const port::MemoryBlock &block : capture.blocks) {
        if (session.memory->load(block.address, block.bytes.data(), block.bytes.size())) {
            loaded++;
        } else {
            std::fprintf(stderr, "replay: block 0x%08x (%zu bytes) does not fit the guest region\n",
                         block.address, block.bytes.size());
        }
    }
    return loaded;
}

/* A capture that needs no game run: one small memory block and a Nop command. It exercises the
 * writer, the reader, the block loader and the submit/queue path against the real renderer. */
port::Capture make_selftest_capture(std::uint32_t frame) {
    port::Capture capture;
    capture.frame = frame;
    port::MemoryBlock block;
    block.address = 0x81000000u; /* somewhere inside the guest image */
    block.bytes.assign(64, 0x5A);
    capture.blocks.push_back(std::move(block));

    port::CommandRecord nop;
    nop.opcode = static_cast<std::uint8_t>(renderer::CommandOpcode::Nop);
    nop.flags = 0;
    nop.data.fill(0);
    capture.commands.push_back(nop);
    return capture;
}

} // namespace

int main(int argc, char **argv) {
  /* A replay can sit in a Vulkan call for minutes, and `timeout` sends SIGTERM, which the default
   * disposition for a C++ process is to terminate on... except that Vulkan's own threads and the
   * renderer's wait thread have made the process ignore it in practice, so `timeout` left orphans
   * that kept writing the same log (three of them once). Exiting on SIGTERM directly makes the
   * tool behave like a tool under `timeout`, with no cleanup to get wrong. */
  std::signal(SIGTERM, [](int) { std::_Exit(1); });
  try {
    std::string assets;
    std::string capture_path;
    std::string selftest_path;
    bool show_window = false;
    bool verbose = false;
    int frames = 1;
    int drain_ms = 20;
    std::string dump_path;
    int until_frame = 0;
    bool scan_frames = false;
    int scan_stride = 1;
    bool probe_clear = false;
    int inspect_draws = 0;
    int inspect_skip = 0;
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--assets") == 0 && i + 1 < argc) {
            assets = argv[++i];
        } else if (std::strcmp(argv[i], "--capture") == 0 && i + 1 < argc) {
            capture_path = argv[++i];
        } else if (std::strcmp(argv[i], "--selftest") == 0 && i + 1 < argc) {
            selftest_path = argv[++i];
        } else if (std::strcmp(argv[i], "--window") == 0) {
            show_window = true;
        } else if (std::strcmp(argv[i], "--verbose") == 0) {
            verbose = true;
        } else if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            frames = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--drain-ms") == 0 && i + 1 < argc) {
            drain_ms = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--dump-frame") == 0 && i + 1 < argc) {
            dump_path = argv[++i];
        } else if (std::strcmp(argv[i], "--until-frame") == 0 && i + 1 < argc) {
            until_frame = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--scan-frames") == 0) {
            scan_frames = true;
        } else if (std::strcmp(argv[i], "--scan-stride") == 0 && i + 1 < argc) {
            scan_stride = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--probe-clear") == 0) {
            probe_clear = true;
        } else if (std::strcmp(argv[i], "--inspect-draws") == 0) {
            /* The count is optional: `--inspect-draws` alone keeps the old behaviour (the first two
             * draws), `--inspect-draws 4` inspects four. */
            inspect_draws = 2;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') {
                inspect_draws = std::atoi(argv[++i]);
            }
        } else if (std::strcmp(argv[i], "--inspect-skip") == 0 && i + 1 < argc) {
            inspect_skip = std::atoi(argv[++i]);
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    if (assets.empty()) {
        usage(argv[0]);
        return 2;
    }

    port::Session *session = port::create_session(assets, show_window, assets);
    if (session == nullptr) {
        std::fprintf(stderr, "replay: session creation failed\n");
        return 1;
    }

    if (capture_path.empty() && selftest_path.empty()) {
        std::printf("replay: session up (Vulkan renderer, flat 4 GiB guest region)\n");
        port::destroy_session(session);
        return 0;
    }

    if (!selftest_path.empty()) {
        const port::Capture written = make_selftest_capture(7);
        if (!port::write_capture(selftest_path, written)) {
            std::fprintf(stderr, "replay: cannot write %s\n", selftest_path.c_str());
            port::destroy_session(session);
            return 1;
        }
        std::printf("replay: wrote a synthetic capture (%zu blocks, %zu commands) to %s\n",
                    written.blocks.size(), written.commands.size(), selftest_path.c_str());
        capture_path = selftest_path;
    }

    port::Capture capture;
    if (!port::load_capture(capture_path, capture)) {
        std::fprintf(stderr, "replay: cannot load capture %s\n", capture_path.c_str());
        port::destroy_session(session);
        return 1;
    }
    std::printf("replay: capture %s: version %u, frame %u, %zu blocks (%.1f MiB), %zu commands\n",
                capture_path.c_str(), capture.version, capture.frame, capture.blocks.size(),
                static_cast<double>(capture.byte_count()) / (1024.0 * 1024.0),
                capture.commands.size());

    const int blocks = load_blocks(*session, capture);
    std::printf("replay: loaded %d/%zu blocks into the guest region\n", blocks, capture.blocks.size());

    /* What the commands are, before running them: the census is the first thing anyone reading a
     * replay wants. */
    std::vector<std::size_t> per_opcode(32, 0);
    for (const port::CommandRecord &command : capture.commands) {
        if (command.opcode < per_opcode.size()) {
            per_opcode[command.opcode]++;
        }
    }
    /* Sync opcodes name *guest* sync objects, and the port has no constructed host object behind
     * them: a capture written by this runtime carries the runtime's fabricated struct, and the
     * emulator's recorder carries the guest struct too. Submitting one hands the renderer a
     * `SceGxmSyncObject` made of whatever bytes are there, `is_cmd_ready` reads a timestamp that
     * never advances, the list is never popped - and once the queue reaches its capacity of 30 the
     * next push blocks forever with no consumer but this thread (ANOM-017). The live sink skips them
     * by default for the same reason, so the replay does too; `REPLAY_KEEP_SYNC_OPCODES=1` puts them
     * back for an experiment that wants to see what happens. */
    std::vector<int> skip_opcodes;
    if (std::getenv("REPLAY_KEEP_SYNC_OPCODES") == nullptr) {
        skip_opcodes.push_back(13);   /* SignalSyncObject */
        skip_opcodes.push_back(14);   /* WaitSyncObject */
    }
    if (const char *const skip = std::getenv("REPLAY_SKIP_OPCODES")) {
        std::string list = skip;
        std::size_t start = 0;
        while (start <= list.size()) {
            const std::size_t comma = list.find(',', start);
            const std::string piece = list.substr(start, comma - start);
            if (!piece.empty()) {
                skip_opcodes.push_back(std::atoi(piece.c_str()));
            }
            if (comma == std::string::npos) {
                break;
            }
            start = comma + 1;
        }
    }

    std::printf("replay: command census:");
    for (std::size_t opcode = 0; opcode < per_opcode.size(); opcode++) {
        if (per_opcode[opcode] != 0) {
            std::printf(" %zu:%zu", opcode, per_opcode[opcode]);
        }
    }
    std::printf("\n");

    /* How much of the frame the capture describes symbolically: a typed command is one whose host
     * pointers the tool can rebuild, the rest replay verbatim. */
    std::vector<std::size_t> per_kind(16, 0);
    std::size_t typed = 0;
    for (const port::CommandRecord &command : capture.commands) {
        if (command.kind < per_kind.size()) {
            per_kind[command.kind]++;
        }
        if (command.kind != static_cast<std::uint8_t>(port::TypedKind::Raw)) {
            typed++;
        }
    }
    std::printf("replay: typed commands:");
    for (std::size_t kind = 0; kind < per_kind.size(); kind++) {
        if (per_kind[kind] != 0) {
            std::printf(" %zu:%zu", kind, per_kind[kind]);
        }
    }
    std::printf(" (%zu of %zu described symbolically)\n", typed, capture.commands.size());

    if (!skip_opcodes.empty()) {
        std::printf("replay: skipping opcodes (raw commands only; typed commands are the resource "
                    "dictionary and are always replayed):");
        for (int opcode : skip_opcodes) {
            std::printf(" %d", opcode);
        }
        std::printf("\n");
    }
    if (frames > 1) {
        std::printf("replay: --frames %d ignored: the command stream is replayed once, in order\n", frames);
    }
    std::string dump_report;
    const ReplayResult result =
        submit_capture(*session, capture, frames, skip_opcodes, drain_ms, verbose, dump_path, dump_report,
                       until_frame, scan_frames, scan_stride, probe_clear, inspect_draws,
                       inspect_skip);
    std::printf("replay: %zu commands: %zu executed and reported a result, %zu executed and reported "
                "nothing, %zu need the translated program (not in the capture), %zu unbound, "
                "%zu skipped by request, %zu not replayed; "
                "%zu failed, %zu left pending; %zu frame(s) presented\n",
                result.commands, result.ok, result.silent, result.needs_program, result.unbound,
                result.skipped, result.not_replayed, result.failed, result.pending, result.frames);
    if (result.aborted) {
        std::printf("replay: stopped early: the renderer's command queue could not drain (ANOM-017); "
                    "a capture written by this runtime needs the sync opcodes skipped, which is the "
                    "default - REPLAY_KEEP_SYNC_OPCODES=1 turns that off\n");
    }

    port::destroy_session(session);
    return result.failed == 0 && result.unbound == 0 && result.pending == 0 && !result.aborted ? 0 : 1;
  } catch (const std::exception &error) {
    /* The renderer's handlers report failures through the command status rather than by throwing,
     * so reaching this means something in the ported code itself threw (vma and vk:: raise on a
     * failed allocation). Report it instead of letting the process abort. */
    std::fflush(stdout);
    std::fprintf(stderr, "replay: failed: %s\n", error.what());
    return 3;
  }
}
