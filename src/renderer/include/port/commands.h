// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The executor the port hands a command stream to (PLAN §8 (b2.0)).
 *
 * Both producers speak the same records - the emulator's recorder writes them into a capture file,
 * the recompiled runtime produces them live - so both submit them through this one path. Replay uses
 * it so its frames keep rendering; the runtime uses it so a live run goes through the *identical*
 * code rather than a lookalike.
 *
 * What is here is exactly the part of `replay_main.cpp` that turns a record into renderer work. The
 * measurement (`--scan-frames`, digests, `--inspect-draws`) stays in the tool.
 *
 * The one question a capture answered and a live run cannot is "is this guest address readable?": a
 * capture carries the pages it needs, and a live run has the whole guest region. That is the
 * `Readable` predicate.
 */
#pragma once

#include <port/capture.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <gxm/types.h>
#include <renderer/commands.h>
#include <renderer/types.h>

namespace vkutil {
struct Image;
}

namespace port {

struct Session;

/* Is `address` readable? Called with the caller's own context, so a capture can answer from its
 * blocks and a live run can answer from the guest region without this file knowing either. */
using Readable = bool (*)(void *context, std::uint32_t address);

/* The resource objects a command stream references, owned by whoever runs the stream (that is the
 * point of the typed commands: the record describes the objects symbolically, the executor
 * constructs real ones).
 *
 * The *slots* matter as much as the objects: `CreateContext`/`CreateRenderTarget` take the address
 * of a `std::unique_ptr`, which the handler fills in, so the slot has to live in stable storage
 * (hence one heap slot per creation) and stay alive for as long as later commands can reference
 * what it holds - in particular while a command payload points at it. */
struct Resources {
    Resources();
    ~Resources();

    std::vector<std::unique_ptr<std::unique_ptr<renderer::Context>>> context_slots;
    std::vector<std::unique_ptr<std::unique_ptr<renderer::RenderTarget>>> target_slots;
    /* Creation parameters copied out of the record: the renderer reads them while the create
     * command runs, and they are kept for the whole stream (they cost a few bytes each). */
    std::vector<std::unique_ptr<SceGxmRenderTargetParams>> target_params;
    /* The colour surface of the last SetContext: a frame's display frame has no info of its own (the
     * game's first frame pushes none), so the surface it drew into stands in for it. */
    SceGxmColorSurface last_color_surface{};
    bool has_color_surface = false;
    /* Every colour surface the frame rendered into (one per scene), so the result can be inspected
     * scene by scene: a frame's last scene is not necessarily the one with content. */
    std::vector<SceGxmColorSurface> color_surfaces;

    struct RenderedSurface {
        std::uint32_t address = 0;
        const vkutil::Image *image = nullptr;
    };
    std::vector<RenderedSurface> frame_images;

    /* A live run owns the whole guest region (its loader and heap are the only writers), so every
     * address in it is real; a capture only carries the pages it recorded, and the executor checks
     * that against the port's page allocator instead. */
    bool trust_guest_memory = false;

    renderer::Context *context(std::uint32_t id) const;
    renderer::RenderTarget *target(std::uint32_t id) const;

    /* What the emulator's GXM module does for a context it has created (SceGxm.cpp,
     * sceGxmCreateContext): commands go through the context's own allocator. The port has no GXM
     * module and no guest command buffer, so the allocator is the process heap - which also means
     * the renderer can free every command it executes, exactly as it does for the emulator. */
    static void install_allocator(renderer::Context &context);

    renderer::Command *allocate(renderer::Context *context) const;
};

/* Rebuilds one command's payload from its typed record: every host pointer the GXM layer left in it
 * is replaced by a pointer this process can dereference. Returns false when the record names a
 * resource the record does not describe. */
bool bind_payload(const CommandRecord &record, Resources &resources, Session &session,
                  renderer::Command &command, std::string &why);

/* The `GXMState` a `SetState` record names (the low half of its first payload word). */
std::uint16_t state_id(const CommandRecord &record);

/* Builds the translated program a `SetState(Program)` names, and reports why when it cannot. */
bool prepare_program_object(Session &session, Readable readable, void *readable_context,
                            const CommandRecord &record, bool &fragment_ready,
                            bool &vertex_ready, std::string &why);

/* What one record did. `ran` is false when its payload could not be bound at all (nothing was
 * submitted); otherwise `status` is what the handler reported - `status_if_silent` when it reported
 * nothing, which is the normal case for a state command. */
struct SubmitResult {
    bool ran = false;
    int status = 0;
    std::string why;
};

/* Runs one record: builds the command, binds its payload, submits it and lets the renderer's batch
 * loop drain it. `drain_ms` is how long that drain may wait (the emulator's own render thread passes
 * a short wait for state and a long one for a frame boundary). */
/* `W2048_TRACE_RECORD_COST=1`: the four parts of one record's cost, printed by the live report. */
void submit_split_report(std::FILE *out);

/* W2048_TRACE_SUBMIT_SPIKES: phases (build, submit, process_batches, post; ms) of the last record,
 * and a one-line description of a record (texture size/format, program address). */
extern bool g_submit_phase_on;
extern double g_submit_phase_ms[4];
void describe_record(const CommandRecord &record, char *buf, std::size_t n);

SubmitResult submit_record(Session &session, Resources &resources, const CommandRecord &record,
                           int drain_ms, int status_if_silent);

/* Presents the frame the records have filled: the emulator's own render thread does this once
 * `process_batches` reports a frame (the NewFrame command sets `should_display`, `render_frame`
 * records the screen pass and `swap_window` presents it). */
/* --frame-counter / W2048_FRAME_LOG: the frame about to be presented (the caller's frame number, the guest vblank
 * count and guest time of its telemetry), set just before present_frame on the same thread. */
void frame_counter_note(std::uint32_t frame, std::uint32_t vblanks, std::uint64_t guest_us, bool have_telem);
bool present_frame(Session &session, const Resources &resources, std::string &report);

/* Submits the scene recorded so far: the renderer submits a scene's commands when the next one starts
 * (or at a mid-scene flush), so whoever ends a frame or leaves a scene calls this. */
void flush_scene(Session &session, renderer::Context *context);

} // namespace port
