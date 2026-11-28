// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors
// Parts derived from Vita3K (https://github.com/Vita3K/Vita3K), GPL-2.0-or-later.

#include <port/commands.h>

#include <port/measure.h>
#include <port/renderer_port.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>

#define XXH_INLINE_ALL
#include <xxhash.h>

#include <display/state.h>
#include <gxm/functions.h>
#include <mem/functions.h>
#include <mem/state.h>
#include <renderer/functions.h>
#include <renderer/gxm_types.h>
#include <renderer/state.h>
#include <renderer/vulkan/state.h>
#include <renderer/vulkan/types.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>
#include <ctime>
#include <string>

#include "../../runtime/paths.h"

namespace port {

Resources::Resources() = default;
Resources::~Resources() = default;

renderer::Context *Resources::context(std::uint32_t id) const {
    return id < context_slots.size() ? context_slots[id]->get() : nullptr;
}

renderer::RenderTarget *Resources::target(std::uint32_t id) const {
    return id < target_slots.size() ? target_slots[id]->get() : nullptr;
}

void Resources::install_allocator(renderer::Context &context) {
    context.alloc_func = [] { return new renderer::Command{}; };
    context.free_func = [](renderer::Command *command) { delete command; };
}

renderer::Command *Resources::allocate(renderer::Context *context) const {
    renderer::Command *command = context != nullptr ? context->alloc_func() : new renderer::Command{};
    std::memset(command->data, 0, sizeof command->data);
    return command;
}

std::uint16_t state_id(const CommandRecord &record) {
    return static_cast<std::uint16_t>(read_u32(record.data.data()) & 0xFFFFu);
}

bool bind_payload(const CommandRecord &record, Resources &resources, Session &session,
                  renderer::Command &command, std::string &why) {
    auto *const data = command.data;
    switch (static_cast<port::TypedKind>(record.kind)) {
    case port::TypedKind::ContextSlot: {
        auto slot = std::make_unique<std::unique_ptr<renderer::Context>>();
        port::write_u64(data, reinterpret_cast<std::uint64_t>(slot.get()));
        resources.context_slots.push_back(std::move(slot));
        return true;
    }
    case port::TypedKind::RenderTargetSlot: {
        /* data[8] is the guest address of the params struct. The GXM module hands the renderer a
         * *host* pointer (the flat region's base plus the guest address) and both the recorder and
         * this tool map that region with Vita3K's own mem::init, so such a pointer is valid here as
         * recorded; a plain guest offset is accepted too and translated. */
        std::uint64_t params = port::read_u64(data + 8);
        if (session.memory->base() != nullptr) {
            const auto base = reinterpret_cast<std::uint64_t>(session.memory->base());
            if (params >= base && params - base < (1ull << 32)) {
                if (!port::GuestMemory::in_region(params - base, sizeof(SceGxmRenderTargetParams))) {
                    why = "render target params outside the guest region";
                    return false;
                }
            } else if (params < (1ull << 32)) {
                params += base;
            } else {
                why = "render target params pointer means nothing in this process";
                return false;
            }
        }
        /* The params are read once, when the command runs, and the guest memory they live in is
         * transient (a stack temporary in the frame that was recorded), so the capture carries
         * their bytes: the tool passes a copy of its own. */
        const std::uint32_t params_size = record.aux.size() >= 4 ? port::read_u32(record.aux.data()) : 0;
        if (params_size != sizeof(SceGxmRenderTargetParams)
            || record.aux.size() < 4 + params_size) {
            why = "render target params not described by the capture";
            return false;
        }
        auto params_copy = std::make_unique<SceGxmRenderTargetParams>();
        std::memcpy(params_copy.get(), record.aux.data() + 4, params_size);
        /* A zero-sized render target is what a capture carries when the GXM layer that recorded it
         * built the parameters from state it did not have; the renderer does not reject it, and the
         * driver path for a zero-sized image never returns (the replay hangs in a wait). Refuse the
         * command instead: the census then says which one it was, and the rest of the stream runs. */
        if (params_copy->width == 0 || params_copy->height == 0) {
            why = "render target with zero size in the capture";
            return false;
        }
        auto slot = std::make_unique<std::unique_ptr<renderer::RenderTarget>>();
        port::write_u64(data, reinterpret_cast<std::uint64_t>(slot.get()));
        port::write_u64(data + 8, reinterpret_cast<std::uint64_t>(params_copy.get()));
        resources.target_params.push_back(std::move(params_copy));
        resources.target_slots.push_back(std::move(slot));
        return true;
    }
    case port::TypedKind::SetContext: {
        const std::uint32_t target_id = port::read_u32(record.aux.data());
        const std::uint32_t surface_flags = port::read_u32(record.aux.data() + 4);
        const std::uint32_t color_size = port::read_u32(record.aux.data() + 8);
        const std::uint32_t depth_size = port::read_u32(record.aux.data() + 12);
        const std::uint8_t *const color_bytes = record.aux.data() + 16;
        const std::uint8_t *const depth_bytes = color_bytes + color_size;
        if (record.aux.size() < 16 + color_size + depth_size || color_size != sizeof(SceGxmColorSurface)
            || depth_size != sizeof(SceGxmDepthStencilSurface)) {
            why = "set-context surfaces not described by the capture";
            return false;
        }
        renderer::RenderTarget *const target = resources.target(target_id);
        if (target_id != port::NO_OBJECT_ID && target == nullptr) {
            why = "set-context render target " + std::to_string(target_id) + " was not created ("
                + std::to_string(resources.target_slots.size()) + " slots, "
                + (target_id < resources.target_slots.size() ? "empty" : "out of range") + ")";
            return false;
        }
        /* The handler takes ownership of both surfaces and deletes them, so they are copies on the
         * heap - the capture carries their bytes because the GXM module had already copied them
         * out of guest memory when it built the command. The flags say whether the pointer the
         * command held was there at all. */
        auto *const color = (surface_flags & 1) != 0 ? new SceGxmColorSurface{} : nullptr;
        auto *const depth = (surface_flags & 2) != 0 ? new SceGxmDepthStencilSurface{} : nullptr;
        if (color != nullptr) {
            std::memcpy(color, color_bytes, color_size);
        }
        if (depth != nullptr) {
            std::memcpy(depth, depth_bytes, depth_size);
        }
        port::write_u64(data, reinterpret_cast<std::uint64_t>(target));
        port::write_u64(data + 8, reinterpret_cast<std::uint64_t>(color));
        port::write_u64(data + 16, reinterpret_cast<std::uint64_t>(depth));
        if (color != nullptr) {
            resources.last_color_surface = *color;
            resources.has_color_surface = true;
            const bool known = std::any_of(resources.color_surfaces.begin(), resources.color_surfaces.end(),
                                           [color](const SceGxmColorSurface &surface) {
                                               return surface.data.address() == color->data.address();
                                           });
            if (!known) {
                resources.color_surfaces.push_back(*color);
            }
        }
        return true;
    }
    case port::TypedKind::ScreenFilter: {
        auto *filter = new std::string(reinterpret_cast<const char *>(record.aux.data() + 4),
                                       port::read_u32(record.aux.data()));
        port::write_u64(data, reinterpret_cast<std::uint64_t>(filter));
        return true;
    }
    case port::TypedKind::NewFrame: {
        const std::uint32_t context_id = port::read_u32(record.aux.data());
        const std::uint32_t info_size = port::read_u32(record.aux.data() + 4);
        const std::uint8_t *const info_bytes = record.aux.data() + 8;
        if (record.aux.size() < 8 + info_size || info_size > sizeof(DisplayFrameInfo)) {
            why = "display frame info not described by the capture";
            return false;
        }
        renderer::Context *const active = resources.context(context_id);
        if (context_id != port::NO_OBJECT_ID && active == nullptr) {
            why = "new-frame context was not created in this capture";
            return false;
        }
        /* The NewFrame handler deletes the DisplayFrameInfo it is handed, and does not own the
         * DisplayState, so one is a copy and the other is the session's own. */
        DisplayFrameInfo *info = nullptr;
        if (info_size != 0) {
            info = new DisplayFrameInfo{};
            std::memcpy(info, info_bytes, info_size);
        }        port::write_u64(data, reinterpret_cast<std::uint64_t>(info));
        port::write_u64(data + 8, reinterpret_cast<std::uint64_t>(session.display.get()));
        port::write_u64(data + 16, reinterpret_cast<std::uint64_t>(active));
        return true;
    }
    case port::TypedKind::DrawStreams: {
        if (record.aux.size() < 4) {
            why = "draw streams aux too small";
            return false;
        }
        const std::uint32_t count = port::read_u32(record.aux.data());
        std::size_t offset = 4;
        for (std::uint32_t i = 0; i < count; i++) {
            if (offset + 8 > record.aux.size()) {
                why = "draw stream header truncated in aux";
                return false;
            }
            const std::uint32_t address = port::read_u32(record.aux.data() + offset);
            const std::uint32_t size = port::read_u32(record.aux.data() + offset + 4);
            offset += 8;
            if (offset + size > record.aux.size()) {
                why = "draw stream bytes truncated in aux";
                return false;
            }
            const void *const bytes = record.aux.data() + offset;
            offset += size;

            if (size == 0) {
                continue;
            }

            if (!port::GuestMemory::in_region(address, size)
                || static_cast<std::uint64_t>(address) + size > 0xFFFFFFFFull
                || (!resources.trust_guest_memory
                    && !is_valid_addr_range(session.memory->state(), address, address + size))) {
                std::printf("replay: draw stream range 0x%08x + %u does not fit loaded pages\n", address, size);
                continue;
            }

            std::memcpy(session.memory->base() + address, bytes, size);
        }
        return true;
    }
    case port::TypedKind::UniformBlockBytes: {
        if (record.aux.size() < 8) {
            why = "uniform block aux too small";
            return false;
        }
        const std::uint32_t address = port::read_u32(record.aux.data());
        const std::uint32_t size = port::read_u32(record.aux.data() + 4);
        if (record.aux.size() < 8 + size) {
            why = "uniform block bytes truncated in aux";
            return false;
        }
        if (size != 0) {
            /* No `is_valid_addr_range` check here, unlike a draw stream: the bytes are in the record,
             * so the block does not need its page to have been captured. The writer stopped asking
             * for the page for exactly that reason, and demanding it rejected every block whose ring
             * page fell outside the capture (540 of a race frame's records). */
            if (!port::GuestMemory::in_region(address, size)
                || static_cast<std::uint64_t>(address) + size > 0xFFFFFFFFull) {
                why = "uniform block range is outside the guest region";
                return false;
            }
            /* Live: hand the renderer a host pointer to the record's own copy instead of writing the bytes back
             * into guest memory. The ring is rewritten by the guest after this call (and, once submit runs on its
             * own thread, while the renderer is still reading), so the executor must never look at the live
             * guest address again. Needs the uniform-snapshot Vita3K patch; W2048_UNIFORM_SNAPSHOT=0 turns it off
             * (the old write-back) for an A/B. */
            static const bool snapshot_on = [] {
                const char *const env = std::getenv("W2048_UNIFORM_SNAPSHOT");
                return env == nullptr || env[0] != '0';
            }();
            if (resources.trust_guest_memory && snapshot_on) {
                static bool announced = false;
                if (!announced) {
                    announced = true;
                    std::fprintf(stderr, "port: live uniform blocks are executed from a bind-time snapshot (W2048_UNIFORM_SNAPSHOT=0 to disable)\n");
                }
                const std::uint8_t *const host = record.aux.data() + 8;
                command.flags |= renderer::Command::FLAG_HOST_SNAPSHOT;
                std::memcpy(command.data + 15, &host, sizeof host);
                return true;
            }
            std::memcpy(session.memory->base() + address, record.aux.data() + 8, size);
        }
        return true;
    }
    case port::TypedKind::Raw:
        return true;
    }
    return true;
}

/* The program state, the uniform buffer state and every draw read the *translated* program: the GXM
 * module attaches it to the guest program it creates (`SceGxmFragmentProgram::renderer_data`, a host
 * object of the process that created it), and the renderer dereferences it directly
 * (renderer/src/state_set.cpp, renderer/src/vulkan/scene.cpp). A capture cannot carry that object,
 * so the port stands in for the module and builds it here - through the renderer's own creation
 * path, which reads the shader cache R2 filled with the whole program census (`set_app` points the
 * cache path at it, docs/notes/r2-shaders.md). What the capture does not have is the blend info the
 * patcher was called with, so none is passed and blending defaults; a frame that relies on it will
 * differ (the same is true of the vertex attributes, which the patcher also supplied).
 *
 * The guest struct itself *is* in the capture (the recorder follows it from the command payload and
 * then the GXP it points at); when it is not, the command is reported and skipped rather than run
 * against whatever the guest memory happens to hold. */
bool prepare_program_object(Session &session, Readable readable, void *readable_context,
                            const CommandRecord &record, bool &fragment_ready,
                            bool &vertex_ready, std::string &why) {
    MemState &mem = session.memory->state();
    renderer::State &renderer = *session.renderer;
    const std::uint32_t program_address = port::read_u32(record.data.data() + 2);
    const bool is_fragment = record.data[6] != 0;
    if (program_address == 0 || !readable(readable_context, program_address)) {
        char text[128];
        std::snprintf(text, sizeof text,
                      "the guest program the state refers to is not in the capture (0x%08x)",
                      program_address);
        why = text;
        return false;
    }

    if (is_fragment) {
        auto *const program = Ptr<SceGxmFragmentProgram>(program_address).get(mem);
        const SceGxmProgram *const gxp = program->program.get(mem);
        if (gxp == nullptr || !readable(readable_context, program->program.address())) {
            char text[160];
            std::snprintf(text, sizeof text,
                          "the GXP the fragment program points at is not in the capture "
                          "(program=0x%08x refcount=%u gxp=0x%08x)",
                          program_address, program->reference_count.load(),
                          program->program.address());
            why = text;
            return false;
        }
        /* If already prepared for this guest program address and GXP, reuse it */
        const uint64_t prog_key = (static_cast<uint64_t>(program->program.address()) << 32) | 1u;
        auto it = session.prepared_programs.find(program_address);
        if (it != session.prepared_programs.end() && it->second == prog_key && program->renderer_data) {
            fragment_ready = true;
            return true;
        }

        /* The captured bytes are a unique_ptr of the recorder's process: replace it without running
         * a destructor on them, then let the renderer build the real object. */
        /* The blend state the patcher was called with: it is not in guest memory, so the recorder
         * attached it to this command (kind 7). Without it the pipeline blends nothing, which is not
         * what the game asked for. */
        std::memset(&program->renderer_data, 0, sizeof program->renderer_data);
        ::new (&program->renderer_data) std::unique_ptr<renderer::FragmentProgram>();
        if (!renderer::create(program->renderer_data, renderer, *gxp, nullptr, renderer.gxp_ptr_map)) {
            why = "the renderer could not create the fragment program (shader cache miss?)";
            return false;
        }
        /* The pipeline's blend state cannot be reconstructed from the frame: the patcher's
         * SceGxmBlendInfo exists nowhere in guest memory, and the renderer keeps it only inside the
         * pipeline it builds - so the capture carries the state itself (kind 7). It is copied over
         * what `create` produced, and the hash the pipeline key is built from is recomputed with it,
         * which is what makes two programs that differ only in blending get their own pipeline.
         * (Passing a zeroed SceGxmBlendInfo here instead would mean colorMask 0 - no colour channel
         * written at all - which is not what "no blend info" means: see the capture format.) */
        if (record.kind == static_cast<std::uint8_t>(port::TypedKind::FragmentProgramState)
            && record.aux.size() >= sizeof(vk::PipelineColorBlendAttachmentState) + 4
            && port::read_u32(record.aux.data()) != 0) {
            auto *const pipeline = reinterpret_cast<renderer::vulkan::VKFragmentProgram *>(
                program->renderer_data.get());
            if (pipeline) {
                std::memcpy(&pipeline->blending, record.aux.data() + 4, sizeof pipeline->blending);
                pipeline->blending_hash = XXH_INLINE_XXH3_64bits(&pipeline->blending, sizeof pipeline->blending);
            }
        }
        session.prepared_programs[program_address] = prog_key;
        fragment_ready = true;
        return true;
    }

    auto *const program = Ptr<SceGxmVertexProgram>(program_address).get(mem);
    const SceGxmProgram *const gxp = program->program.get(mem);
    if (gxp == nullptr || !readable(readable_context, program->program.address())) {
        char text[160];
        std::snprintf(text, sizeof text,
                      "the GXP the vertex program points at is not in the capture "
                      "(program=0x%08x refcount=%u gxp=0x%08x)",
                      program_address, program->reference_count.load(),
                      program->program.address());
        why = text;
        return false;
    }

    /* If already prepared for this guest program address and GXP, reuse it */
    const uint64_t prog_key = (static_cast<uint64_t>(program->program.address()) << 32) | 2u;
    auto it = session.prepared_programs.find(program_address);
    if (it != session.prepared_programs.end() && it->second == prog_key && program->renderer_data) {
        vertex_ready = true;
        return true;
    }
    /* A vertex program holds two std::vectors (its attributes and streams) in guest memory; those
     * are host objects too, so the capture carries their contents and they are rebuilt here. */
    const std::uint32_t attribute_count = port::read_u32(record.aux.data());
    const std::uint32_t stream_count = port::read_u32(record.aux.data() + 4);
    const std::uint32_t attribute_size = port::read_u32(record.aux.data() + 8);
    const std::uint32_t stream_size = port::read_u32(record.aux.data() + 12);
    if (attribute_size != sizeof(SceGxmVertexAttribute) || stream_size != sizeof(SceGxmVertexStream)
        || record.aux.size() < 24 + attribute_count * attribute_size + stream_count * stream_size) {
        why = "the vertex program's attributes/streams are not in the capture";
        return false;
    }
    std::vector<SceGxmVertexAttribute> attributes(attribute_count);
    std::vector<SceGxmVertexStream> streams(stream_count);
    std::memcpy(attributes.data(), record.aux.data() + 24, attribute_count * attribute_size);
    std::memcpy(streams.data(), record.aux.data() + 24 + attribute_count * attribute_size,
                stream_count * stream_size);
    std::memset(&program->attributes, 0, sizeof program->attributes);
    std::memset(&program->streams, 0, sizeof program->streams);
    ::new (&program->attributes) std::vector<SceGxmVertexAttribute>(std::move(attributes));
    ::new (&program->streams) std::vector<SceGxmVertexStream>(std::move(streams));
    std::memcpy(&program->key_hash, record.aux.data() + 16, sizeof program->key_hash);
    std::memset(&program->renderer_data, 0, sizeof program->renderer_data);
    ::new (&program->renderer_data) std::unique_ptr<renderer::VertexProgram>();
    if (!renderer::create(program->renderer_data, renderer, *gxp, renderer.gxp_ptr_map, program->attributes)) {
        why = "the renderer could not create the vertex program (shader cache miss?)";
        return false;
    }
    session.prepared_programs[program_address] = prog_key;
    vertex_ready = true;
    return true;
}

/* Object creation fills a `unique_ptr` slot that a *later* `bind_payload` dereferences, so the
 * command has to have completed before the next record can name the object. This port runs the
 * renderer's command loop in this thread, so completion is normally immediate; the wait is a guard
 * that turns a silently empty slot ("set-context render target N was not created") into a diagnosed
 * failure instead of a hung guest, and it stays correct if a render thread is ever started.
 * `complete_command` writes the status under the renderer's finish lock. A creation is rare (a
 * handful per game), so the wait costs nothing in the steady state. */
static bool wait_until_complete(Session &session, int &status, int silent, int timeout_ms) {
    renderer::State &state = *session.renderer;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::unique_lock<std::mutex> lock(state.command_finish_one_mutex);
    return state.command_finish_one.wait_until(lock, deadline, [&] {
        return status != silent || state.render_abort.load(std::memory_order_relaxed);
    });
}


/* `W2048_TRACE_RECORD_COST=1` splits the constant cost of one record: every record in a live race
 * frame costs about the same 62 us whatever it does (a cull-mode set and a texture bind are within
 * 5 us of each other), so the cost is in the plumbing, not in the handler. These four counters say
 * which part of the plumbing it is. */
namespace {
bool submit_split_on = false;
bool submit_split_init = false;
double split_build = 0.0;      /* allocate + memcpy + payload binding */
double split_submit = 0.0;     /* submit_command_list */
double split_process = 0.0;    /* process_batches (queue wait + handler) */
double split_post = 0.0;       /* the per-record bookkeeping after the batch ran */
} // namespace

/* W2048_TRACE_SUBMIT_SPIKES: the four phases of the LAST submit_record call, read by port_live.cpp. */
bool g_submit_phase_on = false;
double g_submit_phase_ms[4] = {0, 0, 0, 0};

void describe_record(const CommandRecord &record, char *buf, std::size_t n) {
    std::uint32_t w[4] = {0, 0, 0, 0};
    std::memcpy(w, record.data.data(), sizeof w);
    if (record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::SetState)) {
        const std::uint16_t st = state_id(record);
        if (st == static_cast<std::uint16_t>(renderer::GXMState::Texture)) {
            SceGxmTexture texture{};
            std::memcpy(&texture, record.data.data() + 6, sizeof texture);
            std::snprintf(buf, n, "tex %ux%u fmt 0x%x type %u addr 0x%08x",
                          gxm::get_width(texture), gxm::get_height(texture),
                          static_cast<unsigned>(gxm::get_format(texture)),
                          static_cast<unsigned>(texture.texture_type()),
                          static_cast<unsigned>(texture.data_addr << 2));
            return;
        }
        if (st == static_cast<std::uint16_t>(renderer::GXMState::Program)) {
            std::snprintf(buf, n, "%s program 0x%08x kind %u aux %zu",
                          record.data[6] != 0 ? "frag" : "vert", port::read_u32(record.data.data() + 2),
                          static_cast<unsigned>(record.kind), record.aux.size());
            return;
        }
    }
    std::snprintf(buf, n, "data %08x %08x %08x %08x aux %zu", w[0], w[1], w[2], w[3], record.aux.size());
}

void submit_split_report(std::FILE *out) {
    if (!submit_split_on) {
        return;
    }
    std::fprintf(out, "live: submit split (s): build %.3f, submit %.3f, process_batches %.3f, post %.3f\n",
                 split_build, split_submit, split_process, split_post);
}

SubmitResult submit_record(Session &session, Resources &resources, const CommandRecord &record,
                           int drain_ms, int status_if_silent) {
    if (!submit_split_init) {
        submit_split_init = true;
        const char *const env = std::getenv("W2048_TRACE_RECORD_COST");
        submit_split_on = env != nullptr && env[0] != '\0' && env[0] != '0';
    }
    const bool phase_on = submit_split_on || g_submit_phase_on;
    using split_clock = std::chrono::steady_clock;
    /* The timestamps only feed the opt-in `W2048_TRACE_RECORD_COST` split: four clock reads a record on
     * every record was ~2% of a race. */
    const auto split_now = [] {
        return (submit_split_on || g_submit_phase_on) ? split_clock::now() : split_clock::time_point{};
    };
    const auto split_t0 = split_now();
    SubmitResult result;
    renderer::State &renderer = *session.renderer;
    renderer::Context *const context = resources.context(0);
    renderer::Command *const command = resources.allocate(context);
    command->opcode = static_cast<renderer::CommandOpcode>(record.opcode);
    command->flags = record.flags;
    command->status = &result.status;
    command->next = nullptr;
    std::memcpy(command->data, record.data.data(), record.data.size());
    result.status = status_if_silent;

    if (!bind_payload(record, resources, session, *command, result.why)) {
        command->status = nullptr;
        if (context != nullptr) {
            context->free_func(command);
        } else {
            delete command;
        }
        return result;
    }
    /* A `SetState(Texture)` carries the whole `SceGxmTexture`, and the renderer trusts it: a struct
     * whose swizzled size fields are all-ones is 32768x16384, and `swizzled_texture_to_linear_texture`
     * then copies 512 MB out of a 4 GiB guest region that ends sooner - the run dies at guest
     * 0x100000000 and takes the editor with it (ANOM-045).
     *
     * The bound is the SDK's, not a guess: `gxm/texture.h` documents every `sceGxmTextureInit*`
     * width and height as *1..4096*, so no legal texture is wider or taller than that. A decoded
     * dimension outside it is a struct that is not a texture at all (the refused ones are 512x32768,
     * 8192x2048 and 16384x4096, all `CUBE` - and a cube face is square), so refuse the record the
     * same way a zero-sized render target is refused above. */
    /* `W2048_TEXTURE_LIMIT=<n>` raises or disables the bound below (0 or a huge value disables it),
     * which is how the struct behind a refusal is inspected: the guard is a hypothesis about the
     * data, and bisecting it is cheaper than arguing about it. */
    if (record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::SetState)
        && state_id(record) == static_cast<std::uint16_t>(renderer::GXMState::Texture)) {
        /* `W2048_FORCE_TEXTURE_TYPE=<0..7>` rewrites the descriptor's `type` field (w1 bits 29-31)
         * before the renderer sees it. The world pass binds PVRTC-II/UBC textures with `type` 0
         * (LINEAR), a combination GXM does not have and Vita3K does not implement, and a linear read
         * of a block-ordered image is one candidate for the world's banded false colour. A switch
         * rather than an edit: the question is what the picture does when the field changes, and the
         * capture never has to be retaken. */
        static int forced_type = -2;
        if (forced_type == -2) {
            const char *const env = std::getenv("W2048_FORCE_TEXTURE_TYPE");
            forced_type = (env != nullptr && *env != '\0') ? std::atoi(env) : -1;
        }
        if (forced_type >= 0) {
            std::uint32_t words[4] = {0, 0, 0, 0};
            std::memcpy(words, command->data + 6, sizeof words);
            words[1] = (words[1] & ~(7u << 29)) | ((static_cast<std::uint32_t>(forced_type) & 7u) << 29);
            std::memcpy(command->data + 6, words, sizeof words);
        }
        static std::uint64_t limit = 0;
        if (limit == 0) {
            const char *const env = std::getenv("W2048_TEXTURE_LIMIT");
            limit = (env != nullptr) ? std::strtoull(env, nullptr, 0) : 4096;
            if (limit == 0) limit = 0xFFFFFFFFull;
        }
        SceGxmTexture texture{};
        std::memcpy(&texture, command->data + 6, sizeof texture);
        const std::uint32_t texture_width = gxm::get_width(texture);
        const std::uint32_t texture_height = gxm::get_height(texture);
        if (texture_width == 0 || texture_width > limit || texture_height == 0
            || texture_height > limit) {
            std::uint32_t words[4] = {0, 0, 0, 0};
            std::memcpy(words, command->data + 6, sizeof words);
            std::uint32_t head[2] = {0, 0};
            std::memcpy(head, command->data, sizeof head);
            std::fprintf(stderr,
                         "port: refusing SetState(Texture) of %ux%u (type %u, base format 0x%x) - "
                         "outside the SDK's 1..4096 texture limit; op %u kind %u state %u head "
                         "%08x %08x, words %08x %08x %08x %08x, data 0x%08x (ANOM-045)\n",
                         texture_width, texture_height,
                         static_cast<unsigned>(texture.texture_type()),
                         static_cast<unsigned>(gxm::get_base_format(gxm::get_format(texture))),
                         static_cast<unsigned>(record.opcode), static_cast<unsigned>(record.kind),
                         static_cast<unsigned>(state_id(record)), head[0], head[1], words[0],
                         words[1], words[2], words[3],
                         static_cast<unsigned>(texture.data_addr << 2));
            result.ran = false;
            result.why = "texture dimensions outside the SDK's 1..4096 limit";
            command->status = nullptr;
            if (context != nullptr) {
                context->free_func(command);
            } else {
                delete command;
            }
            return result;
        }
    }

    /* Refuse UniformBuffer blocks outside [0, SCE_GXM_REAL_MAX_UNIFORM_BUFFER). Vita3K's UniformBufferSizes
     * has 15 elements; passing index 15 throws std::out_of_range (array::at: __n >= _Nm). */
    if (record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::SetState)
        && state_id(record) == static_cast<std::uint16_t>(renderer::GXMState::UniformBuffer)) {
        std::int32_t block_num = -1;
        std::memcpy(&block_num, command->data + 7, sizeof block_num);
        if (block_num < 0 || block_num >= static_cast<std::int32_t>(SCE_GXM_REAL_MAX_UNIFORM_BUFFER)) {
            std::fprintf(stderr,
                         "port: refusing SetState(UniformBuffer) with invalid block %d (limit is %u)\n",
                         block_num, static_cast<unsigned>(SCE_GXM_REAL_MAX_UNIFORM_BUFFER));
            result.ran = false;
            result.why = "uniform buffer block number outside valid 0..14 range";
            command->status = nullptr;
            if (context != nullptr) {
                context->free_func(command);
            } else {
                delete command;
            }
            return result;
        }
    }

    const auto split_t1 = split_now();
    renderer::CommandList list;
    list.first = command;
    list.last = command;
    renderer::submit_command_list(renderer, context, list);
    const auto split_t2 = split_now();
    const bool is_frame = record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::NewFrame);
    renderer::process_batches(renderer, renderer.features, session.memory->state(), *session.config,
                              is_frame ? 500 : drain_ms);
    const auto split_t3 = split_now();
    /* See wait_until_complete: a create is not usable until its slot is filled. */
    const bool creates_object =
        record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::CreateContext)
        || record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::CreateRenderTarget);
    if (creates_object && result.status == status_if_silent
        && !wait_until_complete(session, result.status, status_if_silent, 5000)) {
        result.ran = false;
        result.why = "the renderer did not complete a creation command";
        return result;
    }
    result.ran = true;
    /* The context's own command allocator (SceGxm.cpp's sceGxmCreateContext installs one): until it
     * is there, anything that makes a command for this context throws bad_function_call. */
    if (renderer::Context *const created = resources.context(0);
        created != nullptr && !created->alloc_func) {
        Resources::install_allocator(*created);
    }
    if (record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::Draw)) {
        auto *const vk = dynamic_cast<renderer::vulkan::VKContext *>(resources.context(0));
        if (vk != nullptr) {
            const vkutil::Image *const image = vk->current_color_base_image != nullptr
                ? vk->current_color_base_image
                : (vk->current_render_target != nullptr
                    ? &reinterpret_cast<renderer::vulkan::VKRenderTarget *>(vk->current_render_target)->color
                    : nullptr);
            if (image != nullptr) {
                const std::uint32_t surface = vk->record.color_surface.data.address();
                const bool known = std::any_of(resources.frame_images.begin(), resources.frame_images.end(),
                                               [surface](const Resources::RenderedSurface &entry) {
                                                   return entry.address == surface;
                                               });
                if (!known) {
                    resources.frame_images.push_back(Resources::RenderedSurface{ surface, image });
                }
            }
        }
    }
    if (phase_on) {
        const auto split_t4 = split_clock::now();
        g_submit_phase_ms[0] = std::chrono::duration<double, std::milli>(split_t1 - split_t0).count();
        g_submit_phase_ms[1] = std::chrono::duration<double, std::milli>(split_t2 - split_t1).count();
        g_submit_phase_ms[2] = std::chrono::duration<double, std::milli>(split_t3 - split_t2).count();
        g_submit_phase_ms[3] = std::chrono::duration<double, std::milli>(split_t4 - split_t3).count();
    }
    if (submit_split_on) {
        const auto split_t4 = split_clock::now();
        split_build += std::chrono::duration<double>(split_t1 - split_t0).count();
        split_submit += std::chrono::duration<double>(split_t2 - split_t1).count();
        split_process += std::chrono::duration<double>(split_t3 - split_t2).count();
        split_post += std::chrono::duration<double>(split_t4 - split_t3).count();
    }
    return result;
}

/* Submits the scene the frame has recorded so far.
 *
 * The renderer records a scene's commands into a command buffer and submits it when the *next* scene
 * starts (or at a mid-scene flush); the last scene of a frame is therefore still unsubmitted when the
 * frame ends. A replay that wants to look at what a frame drew has to flush it itself - this is the
 * same pair `mid_scene_flush` uses (submit, then start the next recording). */
void flush_scene(Session &session, renderer::Context *context) {
    auto *const vk = dynamic_cast<renderer::vulkan::VKContext *>(context);
    if (vk == nullptr || !vk->is_recording) {
        return;
    }
    const SceGxmNotification empty{ Ptr<std::uint32_t>(0), 0 };
    vk->stop_recording(empty, empty, true);
    vk->start_recording();
}

/* Where a live run's wall time goes in the presentation path (ANOM-019): `render_frame` records and
 * submits the frame's scene commands, `swap_window` submits the screen pass and presents it. Both
 * are called from the guest's own thread, so a wait inside either is guest-visible wall time that
 * the process's user time does not count. Off unless `W2048_TRACE_LIVE_TIME` is set. */
namespace {
bool live_time_enabled() {
    static const bool enabled = [] {
        const char *const env = std::getenv("W2048_TRACE_LIVE_TIME");
        return env != nullptr && env[0] != '\0' && env[0] != '0';
    }();
    return enabled;
}

struct LiveTime {
    double render_frame = 0.0;
    double swap_window = 0.0;
    unsigned presents = 0;
};
LiveTime live_time;
} // namespace

bool live_time_active() {
    return live_time_enabled();
}

void live_time_clear() {
    live_time = LiveTime{};
}

void live_time_report(std::FILE *out) {
    if (live_time.presents == 0) {
        return;
    }
    std::fprintf(out,
                 "live: present timing over %u frames: render_frame %.1f s, swap_window %.1f s\n",
                 live_time.presents, live_time.render_frame, live_time.swap_window);
}

/* ---- --frame-counter / W2048_FRAME_LOG (task-111, ANOM-091) -------------------------------------------
 * The frame number is drawn into the presented image after the screen filter, as 7-segment digits made of
 * vkCmdClearAttachments rectangles recorded into the swapchain pass render_frame left open (no pipeline,
 * no shader, no Vita3K change). One CSV row per presented frame is written after swap_window returns. Both are
 * off unless asked for; the off cost is one branch on a function-local static. */
namespace {
struct FrameCounter {
    bool draw = false;
    std::FILE *log = nullptr;
    bool inited = false;
    /* the frame being presented, set by frame_counter_note() on the same thread just before present_frame */
    std::uint32_t frame = 0, vblanks = 1;
    std::uint64_t guest_us = 0, dt_us = 0;
    std::uint64_t prev_guest_us = 0;
    std::uint32_t prev_vblanks = 0;
    bool have_prev = false;
    unsigned rows = 0;
};
FrameCounter g_fc;

void frame_counter_close() {
    if (g_fc.log != nullptr) {
        std::fflush(g_fc.log);
        std::fclose(g_fc.log);
        g_fc.log = nullptr;
    }
}

const FrameCounter &frame_counter_init() {
    if (g_fc.inited) return g_fc;
    g_fc.inited = true;
    const char *on = std::getenv("W2048_FRAME_COUNTER");
    g_fc.draw = on != nullptr && on[0] != '\0' && std::strcmp(on, "0") != 0;
    const char *path = std::getenv("W2048_FRAME_LOG");
    std::string implied;
    if ((path == nullptr || path[0] == '\0') && g_fc.draw) {
        char name[64];
        const std::time_t t = std::time(nullptr);
        std::tm tmv;
        localtime_r(&t, &tmv);
        std::strftime(name, sizeof name, "frames-%Y%m%d-%H%M%S.csv", &tmv);
        implied = w2048_log_path(name);
        path = implied.c_str();
    }
    if (path != nullptr && path[0] != '\0') {
        g_fc.log = std::fopen(path, "w");
        if (g_fc.log == nullptr) {
            std::fprintf(stderr, "frame-log: cannot open %s\n", path);
        } else {
            static char buffer[1 << 16];
            std::setvbuf(g_fc.log, buffer, _IOFBF, sizeof buffer);
            std::fprintf(g_fc.log, "frame,guest_us,host_ns,vblanks,dt_us\n");
            std::atexit(frame_counter_close);
            std::fprintf(stderr, "frame-log: writing %s\n", path);
        }
    }
    return g_fc;
}

/* Seven segments a..g (bit 0..6) per decimal digit. */
constexpr std::uint8_t kSeg[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};

struct Rects {
    std::vector<vk::ClearRect> v;
    void add(int x, int y, int w, int h) {
        v.push_back(vk::ClearRect{ vk::Rect2D{ { x, y }, { static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h) } }, 0, 1 });
    }
};

/* One digit of unit t at (x, y): 3t wide, 5t tall. */
void add_digit(Rects &r, int x, int y, int t, int d) {
    const std::uint8_t m = kSeg[d];
    if (m & 0x01) r.add(x, y, 3 * t, t);               /* a top */
    if (m & 0x02) r.add(x + 2 * t, y, t, 3 * t);       /* b upper right */
    if (m & 0x04) r.add(x + 2 * t, y + 2 * t, t, 3 * t); /* c lower right */
    if (m & 0x08) r.add(x, y + 4 * t, 3 * t, t);       /* d bottom */
    if (m & 0x10) r.add(x, y + 2 * t, t, 3 * t);       /* e lower left */
    if (m & 0x20) r.add(x, y, t, 3 * t);               /* f upper left */
    if (m & 0x40) r.add(x, y + 2 * t, 3 * t, t);       /* g middle */
}

/* Top-left box: black, then "FFFFFFF|V" in white (frame number zero padded to 7 digits, a bar, the vblanks
 * since the previous presented frame clamped to 9). The unit t is 0.9 % of the swapchain height (digits ~4.5 %, readable on phone footage). */
void draw_frame_counter(vk::CommandBuffer cmd, vk::Extent2D extent, std::uint32_t frame, std::uint32_t vblanks) {
    const int t = std::max(2, static_cast<int>(std::lround(extent.height * 0.009)));
    constexpr int frame_digits = 7;
    const int pad = t, step = 4 * t;
    const int box_w = pad + frame_digits * step + 3 * t /* bar gap */ + step + pad - t;
    const int box_h = 5 * t + 2 * pad;
    if (extent.width < static_cast<std::uint32_t>(box_w) || extent.height < static_cast<std::uint32_t>(box_h)) return;
    Rects black, white;
    black.add(0, 0, box_w, box_h);
    int x = pad;
    char digits[16];
    std::snprintf(digits, sizeof digits, "%0*u", frame_digits, frame % 10000000u);
    for (int i = 0; i < frame_digits; i++, x += step) add_digit(white, x, pad, t, digits[i] - '0');
    white.add(x + t / 2 + (t & 1), pad, t, 5 * t);      /* the bar */
    x += 3 * t;
    add_digit(white, x, pad, t, static_cast<int>(std::min(vblanks, 9u)));
    vk::ClearAttachment att{};
    att.aspectMask = vk::ImageAspectFlagBits::eColor;
    att.colorAttachment = 0;
    att.clearValue.color = vk::ClearColorValue{ std::array<float, 4>{ 0.f, 0.f, 0.f, 1.f } };
    cmd.clearAttachments(att, black.v);
    att.clearValue.color = vk::ClearColorValue{ std::array<float, 4>{ 1.f, 1.f, 1.f, 1.f } };
    cmd.clearAttachments(att, white.v);
}
} // namespace

void frame_counter_note(std::uint32_t frame, std::uint32_t vblanks, std::uint64_t guest_us, bool have_telem) {
    if (!frame_counter_init().draw && g_fc.log == nullptr) return;
    g_fc.frame = frame;
    /* vblanks since the previous presented frame; 1 when unknown, as the pacing tracker does */
    g_fc.vblanks = (have_telem && g_fc.have_prev && vblanks >= g_fc.prev_vblanks) ? vblanks - g_fc.prev_vblanks : 1;
    g_fc.dt_us = (have_telem && g_fc.have_prev && guest_us >= g_fc.prev_guest_us) ? guest_us - g_fc.prev_guest_us : 0;
    g_fc.guest_us = guest_us;
    if (have_telem) {
        g_fc.prev_vblanks = vblanks;
        g_fc.prev_guest_us = guest_us;
        g_fc.have_prev = true;
    }
}

bool present_frame(port::Session &session, const port::Resources &resources, std::string &report) {
    if (!resources.has_color_surface) {
        report = "the frame set no colour surface";
        return false;
    }
    /* Which buffer to put on screen. The runtime now sends the composition's surface in the
     * NewFrame record (`DisplayFrameInfo`), and that is authoritative: it is the buffer the game
     * rendered the frame into. The batch's last colour surface is the fallback for captures that
     * predate it - and it is *not* the same thing, which is why a live run used to present a frame
     * buffer the game had only cleared while its composition went elsewhere (ANOM-016). */
    DisplayFrameInfo info{};
    {
        std::lock_guard<std::mutex> guard(session.display->display_info_mutex);
        if (session.display->next_rendered_frame.base.address() != 0) {
            info = session.display->next_rendered_frame;
        }
    }
    const SceGxmColorSurface &surface = resources.last_color_surface;
    /* `pitch` is in *pixels*, not bytes: the renderer compares it against a surface's
     * `stride_bytes` as `pitch * 4` (vulkan/surface_cache.cpp, `sourcing_color_surface_for_presentation`)
     * and uses it as a row length for both the staging copy and the buffer-to-image copy. Multiplying
     * by 4 here made that comparison fail every time, dropped every frame into the staging fallback,
     * and asked it to copy 3840*544*4 bytes into a buffer sized 1024*720*4 - which the GPU reports as
     * VK_ERROR_DEVICE_LOST, and which is where the live run's device went. */
    if (info.base.address() == 0) {
        info.base = surface.data;
        info.pitch = surface.strideInPixels;
        info.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
        info.image_size = { static_cast<int>(surface.width), static_cast<int>(surface.height) };
    }
    {
        std::lock_guard<std::mutex> guard(session.display->display_info_mutex);
        session.display->next_rendered_frame = info;
    }
    session.renderer->should_display = true;
    if (!session.renderer->set_current()) {
        report = "the renderer refused the thread";
        return false;
    }
    const bool timed = live_time_enabled();
    const auto before_render = std::chrono::steady_clock::now();
    session.renderer->render_frame(*session.display, *session.gxm, session.memory->state());
    const auto after_render = std::chrono::steady_clock::now();
    const FrameCounter &fc = frame_counter_init();
    if (fc.draw) {
        auto *const vk_state = dynamic_cast<renderer::vulkan::VKState *>(session.renderer.get());
        if (vk_state != nullptr && vk_state->screen_renderer.current_cmd_buffer) {
            draw_frame_counter(vk_state->screen_renderer.current_cmd_buffer, vk_state->screen_renderer.extent,
                               fc.frame, fc.vblanks);
        }
    }
    {
        /* ANOM-096: swap_window resets the screen renderer's image index, so note it here for the nav dump. */
        auto *const vk_present = dynamic_cast<renderer::vulkan::VKState *>(session.renderer.get());
        if (vk_present != nullptr && vk_present->screen_renderer.current_cmd_buffer &&
            vk_present->screen_renderer.swapchain_image_idx < vk_present->screen_renderer.swapchain_images.size())
            set_last_presented_swapchain_index(static_cast<int>(vk_present->screen_renderer.swapchain_image_idx));
    }
    session.renderer->swap_window();
    const auto after_swap = std::chrono::steady_clock::now();
    if (fc.log != nullptr) {
        timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        std::fprintf(fc.log, "%u,%llu,%llu,%u,%llu\n", fc.frame, static_cast<unsigned long long>(fc.guest_us),
                     static_cast<unsigned long long>(ts.tv_sec) * 1000000000ull + static_cast<unsigned long long>(ts.tv_nsec),
                     fc.vblanks, static_cast<unsigned long long>(fc.dt_us));
        if (++g_fc.rows % 300 == 0) std::fflush(fc.log);
    }
    /* W2048_FRAME_COUNTER_SHOT=<frame>: read the swapchain images back once after that frame is presented (the
     * only way to see the counter in a file; nav.py dumps read the game's surface). Written to
     * $W2048_LIVE_DUMP_DIR (or the log dir) as counter-f<frame>.swapN.png. */
    static const unsigned shot_frame = [] () -> unsigned {
        const char *v = std::getenv("W2048_FRAME_COUNTER_SHOT");
        return v != nullptr ? static_cast<unsigned>(std::strtoul(v, nullptr, 0)) : 0u;
    }();
    if (shot_frame != 0 && fc.frame == shot_frame) {
        const char *d = std::getenv("W2048_LIVE_DUMP_DIR");
        const std::string prefix = std::string((d != nullptr && d[0] != '\0') ? d : w2048_log_path("")) + "/counter-f" + std::to_string(shot_frame);
        std::string shot_report;
        const bool ok = measure_swapchain(session, &prefix, shot_report, ".png");
        std::fprintf(stderr, "frame-counter: swapchain screenshot %s.swap*.png: %s%s\n", prefix.c_str(), shot_report.c_str(), ok ? "" : " (failed)");
    }
    if (timed) {
        using seconds = std::chrono::duration<double>;
        live_time.render_frame += seconds(after_render - before_render).count();
        live_time.swap_window += seconds(after_swap - after_render).count();
        live_time.presents++;
    }
    report = "presented";
    return true;
}

} // namespace port
