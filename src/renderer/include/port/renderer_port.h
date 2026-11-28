// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The renderer port's public interface (PLAN step 7 / CLAUDE_REVIEW §6, serial step 1).
 *
 * The port compiles Vita3K's renderer from its own sources unmodified; what this header adds is
 * the *environment* the renderer expects:
 *
 *   - a flat 4 GiB guest region with guest address == byte offset, which is the model
 *     src/runtime/main.c maps, so the renderer's `Ptr<T>`, `Address` and `MemState` accesses
 *     mean the same thing here as they do in the emulator;
 *   - the state objects the emulator builds around the renderer (`Config`, `FeatureState`,
 *     `DisplayState`, `GxmState`, `renderer::State`) and a `FrameHost` window for Vulkan;
 *   - nothing else: no kernel, no app, no GUI. The emulator-only pieces the renderer references
 *     (its on-screen overlays and the shader translator) are satisfied by link-level stubs in
 *     src/shim_emulator.cpp, documented there.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

struct Config;
struct DisplayState;
struct FeatureState;
struct GxmState;
struct MemState;

namespace renderer {
struct State;
class FrameHost;
} // namespace renderer

namespace port {

/* The flat guest region, exactly as the runtime maps it: 4 GiB, guest address == offset.
 * It is Vita3K's own MemState underneath (mem::init), so the renderer's memory accesses work
 * unchanged, with the whole region mapped read/write for replay. */
class GuestMemory {
public:
    GuestMemory();
    ~GuestMemory();
    GuestMemory(const GuestMemory &) = delete;
    GuestMemory &operator=(const GuestMemory &) = delete;

    /* False when the region could not be mapped or its protection could not be opened. */
    bool ready() const { return ready_; }

    MemState &state() { return *memory_; }
    const MemState &state() const { return *memory_; }

    /* The host pointer guest address 0 maps to, i.e. the base of the flat region. */
    std::uint8_t *base() const;

    /* Declares a guest range as allocated in the port's own allocator without writing to it. A live
     * run allocates guest memory in the runtime, not here, and the renderer resolves a protected
     * page through the access-violation handler, which only unprotects pages the allocator knows:
     * a page the runtime owns but this allocator has never seen is a fatal access. */
    void reserve(std::uint32_t address, std::size_t size);

    /* Guest memory access, for the capture/replay code and for tests. */
    bool load(std::uint32_t address, const void *data, std::size_t size);
    bool store(std::uint32_t address, void *out, std::size_t size) const;

    /* True when [address, address + size) is inside the region. */
    static bool in_region(std::uint64_t address, std::size_t size);

private:
    std::unique_ptr<MemState> memory_;
    bool ready_ = false;
};

/* Everything a replayed frame needs that is not the renderer itself. Created by
 * port::create_session(); `renderer` is non-null only when the Vulkan backend came up. */
struct Session {
    std::unique_ptr<GuestMemory> memory;
    std::unique_ptr<Config> config;
    std::unique_ptr<FeatureState> features;
    std::unique_ptr<DisplayState> display;
    std::unique_ptr<GxmState> gxm;
    std::unique_ptr<renderer::FrameHost> frame;
    std::unique_ptr<renderer::State> renderer;
    /* Where the built-in shaders live (Vita3K's build tree ships shaders-builtin next to its
     * binary); the renderer loads its screen/overlay shaders from here at startup. */
    std::string assets_dir;
    /* Map from guest program address to (gxp_addr << 32 | type_tag) to reuse renderer_data */
    std::unordered_map<std::uint32_t, std::uint64_t> prepared_programs;
};

/* Builds the whole session. `assets_dir` is the directory holding `shaders-builtin/` (pass
 * Vita3K's bin/Release). `show_window` false keeps the SDL window hidden - the replay tool never
 * needs to see it, only to hand Vulkan a surface. Returns null and logs why on failure. */
/* `assets_dir` holds shaders-builtin/ (read-only program data). `cache_dir` is the writable shader/pipeline cache
 * root; empty means `assets_dir` (the offline tools). The live runtime passes w2048_cache_dir(). */
Session *create_session(const std::string &assets_dir, bool show_window = false, const std::string &cache_dir = std::string());

/* The session window's size in SDL window coordinates (the unit of mouse events), as opposed to the
 * drawable's pixels. False when there is no port window. */
bool window_size(const Session &session, int &width, int &height);
void destroy_session(Session *session);
void show_window();

/* Print one `port: window:` line: the client size the window manager actually gave, the borders and the
 * display's usable bounds. */
void log_window_size();
void set_window_title(const char *title);
/* One-line summary of the graphics options for the window title (render size, scale, filter, aniso,
 * windowed/fullscreen); empty until create_session has run. */
const char *graphics_summary();

} // namespace port
