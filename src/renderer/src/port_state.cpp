// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors
// Parts derived from Vita3K (https://github.com/Vita3K/Vita3K), GPL-2.0-or-later.

/* The port's environment: the flat guest region, the state objects the renderer expects, and a
 * Vulkan-capable window. This is the whole of step 1's "memory accesses pointed at the flat
 * guest region": the renderer is not modified, it simply finds a MemState that behaves the way
 * the runtime's mapped region does.
 *
 * A note on the memory model: Vita3K's MemState is a 4 GiB anonymous mapping indexed so that
 * guest address == byte offset (`mem/src/mem.cpp`), which is the same model
 * `src/runtime/main.c` sets up for the interpreter. MemState also has a lazy
 * protect/unprotect path (guest `sceKernelAllocMemBlock`-style protection) that works by
 * faulting and fixing up in a SIGSEGV handler; for replay there is nothing to protect, so the
 * whole region is simply left readable/writable and no handler is involved.
 */

#include <port/renderer_port.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <config/functions.h>
#include <config/state.h>
#include <display/state.h>
#include <features/state.h>
#include <gxm/state.h>
#include <mem/functions.h>
#include <mem/state.h>
#include <renderer/frame_host.h>
#include <renderer/functions.h>
#include <renderer/state.h>
#include <renderer/vulkan/state.h>
#include <util/fs.h>
#include <util/log.h>

#include <sys/mman.h>

namespace port {

namespace {

static SDL_Window *active_sdl_window = nullptr;
class PortFrameHost;
static PortFrameHost *active_frame_host = nullptr;
static std::string g_graphics_summary;

constexpr std::uint64_t REGION_SIZE = 0x100000000ull; /* 4 GiB, guest addresses are 32-bit */

/* The window the renderer draws into. Vita3K's own SDL frontend has one of these already
 * (vita3k/sdl-frontend/src/frame_host.{h,cpp}); this is the same thing without the frontend:
 * a window, and the two questions the renderer asks about it. */
class PortFrameHost final : public renderer::FrameHost, public renderer::VulkanSurfaceProvider {
public:
    /* `requested_scale` is the --res-scale value; <= 0 means "auto" (resolve from the output).
     * The window is created in pixels: no SDL_WINDOW_HIGH_PIXEL_DENSITY, so on a HiDPI desktop the
     * window's pixel size equals its logical size (the compositor upscales) and the 960m x 544m request
     * is the drawable the swapchain gets. Asking for the density flag would make the drawable
     * scale-factor times larger than the render and be a second, unrequested resolution knob. */
    PortFrameHost(bool show, bool fullscreen, float requested_scale) : fullscreen_(fullscreen) {
        /* SDL installs handlers for SIGINT and SIGTERM that turn them into an SDL_EVENT_QUIT,
         * and nothing here pumps events: a live run then ignores `kill` and `timeout`, which is
         * how two of them survived their own 600 s and 900 s timeouts by 88 and 55 minutes
         * (a SIGTERM arrives, the handler returns, the futex wait resumes). The hint makes SDL
         * leave the signals alone so the port's own handler can exit on them. */
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
        SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);

        int out_w = 0, out_h = 0; /* the output the scale is resolved against; 0 = unknown */
        int usable_w = 0, usable_h = 0;
        if (const SDL_DisplayID display = SDL_GetPrimaryDisplay(); display != 0) {
            SDL_Rect usable{};
            if (SDL_GetDisplayUsableBounds(display, &usable)) {
                usable_w = usable.w;
                usable_h = usable.h;
            }
            if (const SDL_DisplayMode *mode = SDL_GetDesktopDisplayMode(display)) {
                out_w = mode->w;
                out_h = mode->h;
            }
        }
        if (!fullscreen) {
            out_w = usable_w;
            out_h = usable_h;
        }
        float scale = requested_scale;
        if (scale <= 0.0f) {
            scale = resolve_auto_scale(fullscreen, out_w, out_h);
            auto_ = true;
            if (out_w <= 0 || out_h <= 0) {
                std::fprintf(stderr, "port: --res-scale auto: no display bounds, using 1.0\n");
            }
        }
        scale_ = scale;
        int win_w = static_cast<int>(std::lround(960.0 * scale));
        int win_h = static_cast<int>(std::lround(544.0 * scale));
        if (!fullscreen && usable_w > 0 && usable_h > 0 && (win_w > usable_w || win_h > usable_h)) {
            /* Clamp keeping 960:544 to what the desktop can show. The render stays 960m x 544m; the
             * screen filter scales it to the smaller window. */
            const double k = std::min(static_cast<double>(usable_w) / win_w, static_cast<double>(usable_h) / win_h);
            win_w = std::max(1, static_cast<int>(win_w * k));
            win_h = std::max(1, static_cast<int>(win_h * k));
            clamped_ = true;
        }
        {
            /* W2048_WINDOW_POS (online-52): the position goes in at creation, where X11/XWayland window managers honour it;
             * SDL_SetWindowPosition after the map is ignored by some of them. */
            SDL_PropertiesID props = SDL_CreateProperties();
            SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "renderer port (replay)");
            SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, win_w);
            SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, win_h);
            SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN, true);
            SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
            SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, !show);
            SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, fullscreen);
            int px = 0, py = 0;
            if (const char *wp = std::getenv("W2048_WINDOW_POS");
                wp != nullptr && !fullscreen && std::sscanf(wp, "%d,%d", &px, &py) == 2) {
                SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, px);
                SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, py);
            }
            window_ = SDL_CreateWindowWithProperties(props);
            SDL_DestroyProperties(props);
        }
        if (window_ == nullptr) {
            LOG_ERROR("port: SDL_CreateWindow failed: {}", SDL_GetError());
        } else {
            active_sdl_window = window_;
            active_frame_host = this;
            if (const char *wp = std::getenv("W2048_WINDOW_POS"); wp != nullptr && !fullscreen) {
                /* `--window-pos X,Y` / W2048_WINDOW_POS (online-52): a multi-instance test tiles its windows. */
                int wx = 0, wy = 0;
                if (std::sscanf(wp, "%d,%d", &wx, &wy) == 2) {
                    SDL_SetWindowPosition(window_, wx, wy);
                }
            }
            usable_w_ = usable_w;
            usable_h_ = usable_h;
            if (!fullscreen) {
                /* Keep 960:544 when the user (or a WM that honours it) resizes. Tiling WMs may ignore it. */
                SDL_SetWindowAspectRatio(window_, 960.0f / 544.0f, 960.0f / 544.0f);
                fit_to_usable();
            }
            if (fullscreen) {
                /* The compositor applies fullscreen asynchronously; wait for it so the size reported
                 * below (and the swapchain extent taken from it) is the desktop's, not the request. */
                SDL_SyncWindow(window_);
            }
        }
    }

    /* The usable bounds exclude panels but not the title bar and borders, which SDL reports only once the
     * window exists. If client + decoration overflow the usable bounds, shrink the client (aspect kept). */
    void fit_to_usable() {
        if (window_ == nullptr || usable_w_ <= 0 || usable_h_ <= 0)
            return;
        SDL_SyncWindow(window_);
        int top = 0, left = 0, bottom = 0, right = 0;
        SDL_GetWindowBordersSize(window_, &top, &left, &bottom, &right);
        int w = 0, h = 0;
        SDL_GetWindowSize(window_, &w, &h);
        const int avail_w = usable_w_ - left - right;
        const int avail_h = usable_h_ - top - bottom;
        if (w <= 0 || h <= 0 || avail_w <= 0 || avail_h <= 0 || (w <= avail_w && h <= avail_h))
            return;
        const double k = std::min(static_cast<double>(avail_w) / w, static_cast<double>(avail_h) / h);
        const int nw = std::max(1, static_cast<int>(w * k));
        const int nh = std::max(1, static_cast<int>(nw * 544.0 / 960.0));
        SDL_SetWindowSize(window_, nw, nh);
        SDL_SyncWindow(window_);
        clamped_ = true;
    }

    /* One line: the client size the WM actually gave, against the usable bounds. */
    void log_actual_size() const {
        if (window_ == nullptr)
            return;
        int pw = 0, ph = 0, lw = 0, lh = 0, t = 0, l = 0, b = 0, r = 0;
        SDL_GetWindowSizeInPixels(window_, &pw, &ph);
        SDL_GetWindowSize(window_, &lw, &lh);
        SDL_GetWindowBordersSize(window_, &t, &l, &b, &r);
        std::fprintf(stderr,
                     "port: window: client %dx%d px (logical %dx%d) aspect %.3f, borders t%d l%d b%d r%d, "
                     "usable bounds %dx%d, fullscreen %s\n",
                     pw, ph, lw, lh, ph > 0 ? static_cast<double>(pw) / ph : 0.0, t, l, b, r, usable_w_, usable_h_,
                     fullscreen_ ? "yes" : "no");
    }

    /* The multiplier the window was sized for (the --res-scale value, or what auto resolved to). */
    float resolved_scale() const { return scale_; }
    bool scale_was_auto() const { return auto_; }
    bool fullscreen() const { return fullscreen_; }
    bool window_clamped() const { return clamped_; }

    /* auto: fullscreen -> the smallest quarter step whose 960m x 544m covers the letterboxed picture
     * on the output (the picture is 960s x 544s with s = min(W/960, H/544)), i.e. ceil(4s)/4;
     * windowed -> the largest quarter step whose window fits the usable bounds. Range 0.5 to 8. */
    static float resolve_auto_scale(bool fullscreen, int out_w, int out_h) {
        if (out_w <= 0 || out_h <= 0) {
            return 1.0f;
        }
        const double s = std::min(out_w / 960.0, out_h / 544.0);
        double q = fullscreen ? std::ceil(s * 4.0 - 1e-9) : std::floor(s * 4.0 + 1e-9);
        q = std::min(32.0, std::max(2.0, q));
        return static_cast<float>(q / 4.0);
    }

    ~PortFrameHost() override {
        if (active_frame_host == this)
            active_frame_host = nullptr;
        if (active_sdl_window == window_) {
            active_sdl_window = nullptr;
        }
        if (window_ != nullptr) {
            SDL_DestroyWindow(window_);
        }
    }

    renderer::DisplayHandle handle() const override { return {}; }

    const renderer::VulkanSurfaceProvider *vulkan_surface_provider() const override { return this; }

    std::vector<const char *> instance_extensions() const override {
        Uint32 count = 0;
        const char *const *extensions = SDL_Vulkan_GetInstanceExtensions(&count);
        if (extensions == nullptr) {
            LOG_ERROR("port: SDL_Vulkan_GetInstanceExtensions failed: {}", SDL_GetError());
            return {};
        }
        return { extensions, extensions + count };
    }

    VkSurfaceKHR create_surface(VkInstance instance) const override {
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        if (window_ == nullptr || !SDL_Vulkan_CreateSurface(window_, instance, nullptr, &surface)) {
            LOG_ERROR("port: SDL_Vulkan_CreateSurface failed: {}", SDL_GetError());
            return VK_NULL_HANDLE;
        }
        return surface;
    }

    void destroy_surface(VkInstance instance, VkSurfaceKHR surface) const override {
        SDL_Vulkan_DestroySurface(instance, surface, nullptr);
    }

    int drawable_width() const override { return drawable_size().first; }
    int drawable_height() const override { return drawable_size().second; }

    /* The window in pixels (SDL_GetWindowSizeInPixels); 960x544 if there is no window. */
    std::pair<int, int> drawable_size() const {
        int w = 0, h = 0;
        if (window_ != nullptr && SDL_GetWindowSizeInPixels(window_, &w, &h) && w > 0 && h > 0) {
            return { w, h };
        }
        return { 960, 544 };
    }

    /* The window in SDL's logical coordinates, the unit mouse events arrive in. */
    std::pair<int, int> window_size() const {
        int w = 0, h = 0;
        if (window_ != nullptr && SDL_GetWindowSize(window_, &w, &h) && w > 0 && h > 0) {
            return { w, h };
        }
        return drawable_size();
    }

    std::vector<std::string> font_dirs() const override { return {}; }

    void *get_proc_address(const char *name) const override {
        (void)name;
        return reinterpret_cast<void *>(SDL_Vulkan_GetVkGetInstanceProcAddr());
    }

    bool make_current() override { return true; }
    void done_current() override {}
    void swap_buffers() override {}
    bool set_vsync(bool enabled) override { return true; }
    void prepare_for_render_thread() override {}

private:
    SDL_Window *window_ = nullptr;
    int usable_w_ = 0, usable_h_ = 0;
    bool fullscreen_ = false;
    bool auto_ = false;
    bool clamped_ = false;
    float scale_ = 1.0f;
};

} // namespace

/* -------------------------------------------------------------------------- GuestMemory */

GuestMemory::GuestMemory()
    : memory_(std::make_unique<MemState>()) {
    if (!init(*memory_, false)) {
        LOG_ERROR("port: mem::init failed");
        return;
    }
    std::uint8_t *const region = memory_->memory.get();
    if (region == nullptr) {
        LOG_ERROR("port: no guest region");
        return;
    }
    /* No guest protection to honour in a replay: make every page readable and writable, which is
     * what the runtime's own mapping looks like (main.c maps it PROT_READ|PROT_WRITE). */
    if (mprotect(region, REGION_SIZE, PROT_READ | PROT_WRITE) != 0) {
        LOG_ERROR("port: mprotect on the guest region failed");
        return;
    }
    ready_ = true;
}

GuestMemory::~GuestMemory() {
    if (memory_) {
        deinit_mem(*memory_);
    }
}

std::uint8_t *GuestMemory::base() const {
    return ready_ ? memory_->memory.get() : nullptr;
}

bool GuestMemory::in_region(std::uint64_t address, std::size_t size) {
    return address + size <= REGION_SIZE;
}

bool GuestMemory::load(std::uint32_t address, const void *data, std::size_t size) {
    if (!ready_ || !in_region(address, size)) {
        return false;
    }
    reserve(address, size);
    std::memcpy(base() + address, data, size);
    return true;
}

/* The renderer takes ownership of the guest pages it renders into (the Vulkan surface cache protects
 * them to track GPU writes) and resolves a CPU access through the access-violation handler, which
 * only unprotects pages the *allocator* knows about - a page that was merely written looks
 * unallocated and any access to it while protected is fatal ("Unhandled access to ..."). A real
 * session gets this for free because the game allocates its own memory; a live run has to declare
 * what its own allocator handed out. */
void GuestMemory::reserve(std::uint32_t address, std::size_t size) {
    if (!ready_ || !in_region(address, size) || size == 0) {
        return;
    }
    if (is_valid_addr_range(*memory_, address, address + size)) {
        return;
    }
    /* `mem::alloc` only searches for the first fit, so the range is reserved exactly where the
     * capture says it belongs - the same three bookkeeping steps `mem.cpp`'s own
     * `alloc_inner(..., force = true)` does for a forced allocation (bitmap, alloc table, and
     * making the pages accessible). */
    MemState &mem = *memory_;
    /* mem.cpp's page unit (`STANDARD_PAGE_SIZE = KiB(4)`); the allocator and the alloc table are
     * both indexed in it. */
    constexpr std::uint32_t PAGE_SIZE = 4096;
    const std::uint32_t first_page = address / PAGE_SIZE;
    const std::uint32_t page_count = align(static_cast<std::uint32_t>(size), PAGE_SIZE) / PAGE_SIZE;
    if (mem.allocator.allocate_at(first_page, page_count) < 0) {
        LOG_WARN("port: the guest range at 0x{:08x} ({} pages) overlaps something already "
                 "reserved; a protected access to it would be fatal",
                 address, page_count);
    } else {
        mem.alloc_table[first_page].allocated = 1;
        mem.alloc_table[first_page].size = page_count;
    }
}

bool GuestMemory::store(std::uint32_t address, void *out, std::size_t size) const {
    if (!ready_ || !in_region(address, size)) {
        return false;
    }
    std::memcpy(out, base() + address, size);
    return true;
}

/* ----------------------------------------------------------------------------- Session */

bool window_size(const Session &session, int &width, int &height) {
    const auto *host = dynamic_cast<const PortFrameHost *>(session.frame.get());
    if (host == nullptr) {
        return false;
    }
    const auto size = host->window_size();
    width = size.first;
    height = size.second;
    return true;
}

Session *create_session(const std::string &assets_dir, bool show_window, const std::string &cache_dir_in) {
    auto session = std::make_unique<Session>();
    session->assets_dir = assets_dir;

    session->memory = std::make_unique<GuestMemory>();
    if (!session->memory->ready()) {
        LOG_ERROR("port: guest memory is not usable");
        return nullptr;
    }

    session->config = std::make_unique<Config>();
    session->config->current_config.gpu_idx = 0;
    /* The memory mapping is left at the Config default, "double-buffer" (config/state.h): that is
     * what a real Vita3K session runs with on this hardware (the emulator's own log line says
     * "Using the following memory mapping method: Double buffer"), and it is the method the
     * display/texture paths expect - `VKState::map_memory` has no case for "disabled" at all, it
     * logs "Mapping method not handled" and maps nothing, which is what made the display path read
     * a PROT_NONE guest page and fault. */

    /* `W2048_PORT_NOMAP=1` turns the renderer's host memory mapping off. It is a diagnostic: with the
     * mapping on, the renderer aliases guest pages with Vulkan allocations (`VKState::map_memory`),
     * which is where a live run's first device loss points, and the way to tell a mapping fault from a
     * bad draw is to run the same stream without it. */
    if (const char *const nomap = std::getenv("W2048_PORT_NOMAP"); nomap != nullptr && nomap[0] != '0') {
        session->config->current_config.memory_mapping = "disabled";
    }
    /* Vita3K's config default is validation-layer = true; with the Khronos layer installed every run
     * enabled it and submit cost ~4x (12-15 ms vs 3.3-3.7 ms), starving audio (task-62). Off unless
     * W2048_VULKAN_VALIDATION is set. */
    session->config->validation_layer = false;                  /* what renderer.cpp:462 reads */
    session->config->current_config.validation_layer = false;
    if (const char *const val = std::getenv("W2048_VULKAN_VALIDATION"); val != nullptr && val[0] != '0') {
        session->config->validation_layer = true;
        session->config->current_config.validation_layer = true;
    }
    session->features = std::make_unique<FeatureState>();
    session->display = std::make_unique<DisplayState>();
    session->gxm = std::make_unique<GxmState>();
    PortFrameHost *frame_host = nullptr;
    {
        /* --res-scale / --fullscreen arrive as environment (main.c): the window is sized before the
         * renderer exists, and the renderer's multiplier is then taken from the same resolved value. */
        float req = 1.0f;
        if (const char *e = std::getenv("W2048_RES_SCALE"); e && *e) {
            req = (std::strcmp(e, "auto") == 0) ? 0.0f : static_cast<float>(std::atof(e));
        }
        const char *fs = std::getenv("W2048_FULLSCREEN");
        const bool fullscreen = fs != nullptr && fs[0] != '\0' && fs[0] != '0';
        auto host = std::make_unique<PortFrameHost>(show_window, fullscreen, req);
        frame_host = host.get();
        session->frame = std::move(host);
    }

    /* The renderer loads its own built-in shaders (screen filters, overlay) from
     * <static_assets_path>/shaders-builtin at startup, so that path has to be real. */
    Root root_paths;
    /* Read-only program data (shaders-builtin) and the writable cache are different places when the program is
     * installed (<prefix>/share/w2k48-recomp vs $XDG_CACHE_HOME/w2k48-recomp); in a checkout both are cache/. */
    root_paths.set_static_assets_path(assets_dir);
    const std::string cache_dir = cache_dir_in.empty() ? assets_dir : cache_dir_in;
    root_paths.set_log_path(cache_dir);
    root_paths.set_cache_path(cache_dir);

    /* The Vita3K patches that used to change the reference emulator's behaviour for everyone are now opt-in
     * (task 55). The live port keeps 3 s fence/condvar timeouts that log "[vulkan-hang]" unless the user set
     * the variable. The present mode is the stock preference (mailbox > fifo_relaxed > fifo; Fifo on the
     * development machine) since task-116: Immediate gave bursts of irregular frames that Fifo did not
     * (ANOM-091, task-114). A run that asks for no frame limit needs the uncapped mode, so
     * W2048_NO_FRAME_LIMIT=1 implies Immediate; W2048_V3K_IMMEDIATE_PRESENT=0/1 set by the user wins. */
    {
        const char *const imm = std::getenv("W2048_V3K_IMMEDIATE_PRESENT");
        const char *const nofl = std::getenv("W2048_NO_FRAME_LIMIT");
        const bool user_set = imm != nullptr && imm[0] != '\0';
        const char *why;
        if (user_set) {
            why = (imm[0] == '1') ? "W2048_V3K_IMMEDIATE_PRESENT=1 set by the user" : "W2048_V3K_IMMEDIATE_PRESENT is set but not 1: stock preference";
        } else if (nofl != nullptr) {
            setenv("W2048_V3K_IMMEDIATE_PRESENT", "1", 0);
            why = "W2048_NO_FRAME_LIMIT is set (uncapped run)";
        } else {
            why = "default: stock preference (mailbox > fifo_relaxed > fifo)";
        }
        const bool immediate = (std::getenv("W2048_V3K_IMMEDIATE_PRESENT") != nullptr) &&
                               std::getenv("W2048_V3K_IMMEDIATE_PRESENT")[0] == '1';
        std::fprintf(stderr, "port: present mode: %s (%s)\n", immediate ? "Immediate" : "stock", why);
    }
    setenv("W2048_V3K_FENCE_TIMEOUT_MS", "1", 0); /* 1 = the old 3000 ms */

    if (!renderer::init(*session->frame, session->renderer, renderer::Backend::Vulkan, *session->config, root_paths)) {
        LOG_ERROR("port: renderer::init failed (backend Vulkan)");
        return nullptr;
    }
    /* The emulator names the app when it starts one, and that call is what builds `shaders_path`
     * (`cache_path / "shaders" / title_id / self_name`), the directory the renderer reads its shader
     * cache from. Without it the path is empty and the cache would land in the working directory;
     * the title id is the one the translated census was built for (docs/notes/r2-shaders.md). */
    session->renderer->set_app("PCSA00015", "eboot");
    /* The emulator applies its renderer configuration right after the renderer is created
     * (app_init.cpp: `apply_renderer_config`); the port has to do the same for the settings the
     * renderer reads out of its own state rather than out of the Config. The important one today is
     * `res_multiplier`: it scales every render target and the screen, nothing initialises it, and a
     * zero turns the first CreateRenderTarget into a zero-sized image (the driver refuses it). */
    {
        renderer::State &renderer = *session->renderer;
        Config::CurrentConfig &cc = session->config->current_config;
        /* Graphics options from the live binary's flags (--res-scale, --screen-filter, --aniso);
         * absent means the Config defaults. main.c has validated the values. */
        if (frame_host != nullptr)
            cc.resolution_multiplier = frame_host->resolved_scale();
        if (const char *e = std::getenv("W2048_SCREEN_FILTER"); e && *e)
            cc.screen_filter = e;
        if (const char *e = std::getenv("W2048_ANISO"); e && *e)
            cc.anisotropic_filtering = std::atoi(e);
        {
            char line[200];
            std::snprintf(line, sizeof(line),
                          "port: graphics: res-scale %.2f%s (render %dx%d), window %dx%d drawable %dx%d%s, "
                          "fullscreen %s, filter %s, aniso %d",
                          static_cast<double>(cc.resolution_multiplier),
                          frame_host != nullptr && frame_host->scale_was_auto() ? " (auto)" : "",
                          static_cast<int>(960 * cc.resolution_multiplier),
                          static_cast<int>(544 * cc.resolution_multiplier),
                          frame_host != nullptr ? frame_host->window_size().first : 0,
                          frame_host != nullptr ? frame_host->window_size().second : 0,
                          frame_host != nullptr ? frame_host->drawable_width() : 0,
                          frame_host != nullptr ? frame_host->drawable_height() : 0,
                          frame_host != nullptr && frame_host->window_clamped() ? " (clamped to desktop)" : "",
                          frame_host != nullptr && frame_host->fullscreen() ? "yes" : "no",
                          cc.screen_filter.c_str(), static_cast<int>(cc.anisotropic_filtering));
            LOG_INFO("{}", line);
            std::fprintf(stderr, "%s\n", line);
            {
                char sum[160];
                const float m = cc.resolution_multiplier;
                std::snprintf(sum, sizeof(sum), "%dx%d (%gx%s) | %s | AF %dx | %s",
                              static_cast<int>(960 * m), static_cast<int>(544 * m), static_cast<double>(m),
                              frame_host != nullptr && frame_host->scale_was_auto() ? " auto" : "",
                              cc.screen_filter.c_str(), static_cast<int>(cc.anisotropic_filtering),
                              frame_host != nullptr && frame_host->fullscreen() ? "fullscreen" : "windowed");
                g_graphics_summary = sum;
            }
        }
        /* `renderer::State`'s scalar members have no initialisers, and the object is built through
         * `VKState`'s user-written constructor, so they hold whatever the allocation held. The
         * emulator's own render thread runs `render_frame` on its first iteration and that clears
         * `should_display`; the port has no render thread, and `process_batches` begins with
         * `while (!should_display)`, so a non-zero garbage value makes it silently skip every
         * command - the first GXM records are queued, never executed, and a live run stalls at its
         * first scene. Observed as `should_display=109` and "render target 2 was not created". */
        renderer.should_display = false;
        renderer.context = nullptr;
        renderer.res_multiplier = cc.resolution_multiplier;
        renderer.set_vsync_state(cc.v_sync);
        renderer.set_surface_sync_state(cc.disable_surface_sync);
        renderer.set_screen_filter(cc.screen_filter);
        if (cc.screen_filter == "FSR") {
            /* set_screen_filter queues a command; the filter object is built on the first
             * processed batch, so report the swapchain format that decides FSR vs bilinear. */
            if (auto *vk = dynamic_cast<renderer::vulkan::VKState *>(session->renderer.get())) {
                const bool rgba8 = vk->screen_renderer.surface_format.format == vk::Format::eR8G8B8A8Unorm;
                std::fprintf(stderr, "port: graphics: FSR requested, swapchain format %s (%s)\n",
                             vk::to_string(vk->screen_renderer.surface_format.format).c_str(),
                             rgba8 ? "RGBA8, FSR applies" : "not RGBA8, Vita3K falls back to bilinear");
            }
        }
        renderer.set_anisotropic_filtering(cc.anisotropic_filtering);
        renderer.set_stretch_display(cc.stretch_the_display_area);
        /* Compile pipelines synchronously. With async compilation the first draw that needs a new
         * pipeline is skipped while a worker thread compiles it (`retrieve_pipeline` returns the
         * "compiling" placeholder and `draw` returns early), which assumes the emulator's continuous
         * render loop; a replay walks a frame's commands back to back and has no such slack. */
        renderer.set_async_compilation(false);
    }
    /* The second half of the renderer's own setup, which the emulator runs once a game is loaded
     * (app_init.cpp: `state.renderer->late_init(state.cfg, state.app_path, state.mem)`): it builds
     * the pipeline cache, the texture cache and the default memory mapping. Without it the state a
     * context construction reads (the uniform descriptor set layout, for one) is not there yet, and
     * the first CreateContext command crashes inside the driver. */
    session->renderer->late_init(*session->config, std::string_view(), session->memory->state());
    if (auto *vk_state = dynamic_cast<renderer::vulkan::VKState *>(session->renderer.get())) {
        vk_state->pipeline_cache.read_pipeline_cache();
        /* Page protection instead of hashing: the stock cache hashes the first mip of every
         * texture on every bind (~32 us per bind, ~760 binds per race frame, on the guest thread).
         * With protection a texture is re-checked only when the guest writes to it (GUARDRAILS 74
         * is why the write trap works). Measured on the seed-43 attract race: submit 17.8 -> 8.6 ms,
         * frame 38.9 -> 29.8 ms; checked by eye in races and menus. `W2048_TEXTURE_PROTECT=0` goes
         * back to hashing, for bisecting a stale texture. */
        const char *const protect = std::getenv("W2048_TEXTURE_PROTECT");
        if (protect == nullptr || protect[0] != '0') {
            vk_state->texture_cache.use_protect = true;
        } else {
            LOG_INFO("port: texture cache hashes every bind (W2048_TEXTURE_PROTECT=0)");
        }
    }
    LOG_INFO("port: renderer created (backend Vulkan, {}x{})",
             session->frame->drawable_width(), session->frame->drawable_height());
    return session.release();
}

void destroy_session(Session *session) {
    if (session == nullptr) {
        return;
    }
    /* The emulator's shutdown order (app_init.cpp / session_controller.cpp): the renderer is asked
     * to clean up, then destroyed, then the frame host drops the render context (the Vulkan
     * instance/surface it owns). Destroying the renderer without that aborts: its own teardown
     * throws inside a destructor. */
    if (session->renderer != nullptr) {
        /* The emulator's teardown runs after a render loop has drained; a replay can finish with the
         * frame's GPU work still in flight, and `cleanup()` waits on it (with memory mapping enabled
         * it also frees the buffers guest memory is mapped into). Asking the device to idle first
         * lets those fences complete instead of deadlocking the teardown. */
        if (auto *const vk = dynamic_cast<renderer::vulkan::VKState *>(session->renderer.get())) {
            vk->device.waitIdle();
        }
        session->renderer->cleanup();
        session->renderer.reset();
    }
    if (session->frame != nullptr) {
        session->frame->destroy_render_context();
    }
    delete session;
}

void log_window_size() {
    if (active_frame_host != nullptr)
        active_frame_host->log_actual_size();
}

void show_window() {
    if (active_sdl_window != nullptr) {
        SDL_ShowWindow(active_sdl_window);
        SDL_RaiseWindow(active_sdl_window);
    }
}

const char *graphics_summary() { return g_graphics_summary.c_str(); }

void set_window_title(const char *title) {
    if (active_sdl_window != nullptr && title != nullptr) {
        SDL_SetWindowTitle(active_sdl_window, title);
    }
}

} // namespace port
