// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

#pragma once

#include <cstdint>
#include <string>
#include <vkutil/vkutil.h>

namespace vkutil {
struct Image;
}

namespace renderer {
struct Context;
}

namespace port {

struct Session;

/* Reads one of the renderer's colour images back to host memory: statistics always, a PPM when a
 * path is given. The frame renders into a different image per scene (the surface cache's framebuffer
 * for each colour surface), so a caller that wants to know where a frame's content is has to be able
 * to ask about any of them, not just the last. */
bool measure_image(Session &session, const vkutil::Image *image, const std::string &path,
                   std::string &report, bool probe_clear = false);

/* xxh64 of a colour image's pixels, normalised to R,G,B,A byte order (W2048_FRAME_HASH). The
 * centre pixel is returned as 0xRRGGBBAA so the channel order can be checked against a PPM dump. */
bool hash_image(Session &session, const vkutil::Image *image, std::uint64_t &hash,
                std::uint32_t &centre_rgba, std::string &report);

/* vkDeviceWaitIdle (W2048_FRAME_HASH_SYNC: the same GPU synchronisation the hash readback has,
 * applied to every frame outside the hash window). */
void wait_device_idle(Session &session);

/* The image the renderer is drawing into right now: `start_render_pass` renders into the surface
 * cache's framebuffer (`VKContext::current_color_base_image`), not into the render target's own
 * image. */
const vkutil::Image *current_colour_image(renderer::Context *context);

/* Measures the colour target currently bound to context. */
bool dump_colour_target(Session &session, renderer::Context *context, const std::string &path,
                        std::string &report, bool probe_clear = false);

/* A raw-image variant for the swapchain: the swapchain image is in ePresentSrcKHR after present,
 * so barrier it to eTransferSrcOptimal for the copy and back to ePresentSrcKHR afterwards. */
bool measure_vk_image(Session &session, vk::Image image, vk::Format format, uint32_t width, uint32_t height,
                      const std::string &path, std::string &report);

/* Measures all swapchain images after present, reporting the best (highest non-black %) and count.
 * Dumps <prefix>.swap<i>.ppm if path_prefix is non-null and non-empty. */
bool measure_swapchain(Session &session, const std::string *path_prefix, std::string &report,
                       const char *extension = ".ppm", int only_index = -1);

/* The swapchain image index the last present went to (set just before swap_window, which resets the
 * screen renderer's own index), or -1 before the first present. Pass it as `only_index` to dump just the
 * presented frame instead of every slot (ANOM-096). */
int last_presented_swapchain_index();
void set_last_presented_swapchain_index(int idx);

} // namespace port
