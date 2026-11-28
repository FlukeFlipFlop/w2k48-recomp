// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors
// Parts derived from Vita3K (https://github.com/Vita3K/Vita3K), GPL-2.0-or-later.

#include <port/measure.h>

#include <port/renderer_port.h>
#include <renderer/vulkan/state.h>
#include <renderer/vulkan/types.h>
#include <vkutil/objects.h>
#include <vkutil/vkutil.h>

#define XXH_INLINE_ALL
#include <xxhash.h>

#include <algorithm>
#include <atomic>
#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <zlib.h>

namespace port {

namespace {

/* A PNG for the long-run screenshots and corruption dumps (a 960x544 PPM is 1.5 MB, a PNG of a game
 * frame a few hundred KB). Level 3 deflate; one IDAT; filter 0. */
void put_be32(std::vector<std::uint8_t> &out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v >> 24)); out.push_back(static_cast<std::uint8_t>(v >> 16));
    out.push_back(static_cast<std::uint8_t>(v >> 8)); out.push_back(static_cast<std::uint8_t>(v));
}
void put_chunk(std::vector<std::uint8_t> &out, const char *type, const std::uint8_t *data, std::size_t size) {
    put_be32(out, static_cast<std::uint32_t>(size));
    const std::size_t at = out.size();
    out.insert(out.end(), type, type + 4);
    if (size) out.insert(out.end(), data, data + size);
    const uLong crc = crc32(crc32(0L, Z_NULL, 0), out.data() + at, static_cast<uInt>(size + 4));
    put_be32(out, static_cast<std::uint32_t>(crc));
}
bool write_png_rgb(const std::string &path, const std::vector<std::uint8_t> &rgb, std::uint32_t width, std::uint32_t height) {
    std::vector<std::uint8_t> raw;
    raw.reserve(rgb.size() + height);
    for (std::uint32_t y = 0; y < height; y++) {
        raw.push_back(0);
        raw.insert(raw.end(), rgb.begin() + static_cast<std::size_t>(y) * width * 3,
                   rgb.begin() + static_cast<std::size_t>(y + 1) * width * 3);
    }
    uLongf zsize = compressBound(static_cast<uLong>(raw.size()));
    std::vector<std::uint8_t> z(zsize);
    if (compress2(z.data(), &zsize, raw.data(), static_cast<uLong>(raw.size()), 3) != Z_OK) return false;
    std::vector<std::uint8_t> out = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    std::vector<std::uint8_t> ihdr;
    put_be32(ihdr, width); put_be32(ihdr, height);
    ihdr.push_back(8); ihdr.push_back(2); ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
    put_chunk(out, "IHDR", ihdr.data(), ihdr.size());
    put_chunk(out, "IDAT", z.data(), zsize);
    put_chunk(out, "IEND", nullptr, 0);
    std::FILE *f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) return false;
    const bool ok = std::fwrite(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}

/* Bytes per texel of the image's real format. The staging buffer must be this big: the analysis
 * below reads 4 bytes per pixel (it assumes an 8-bit RGBA layout), but vkCmdCopyImageToBuffer writes
 * the full texel, so an R16G16B16A16 target (8 B) overran a 4 B/px buffer. */
std::size_t texel_bytes(vk::Format format) {
    switch (format) {
    case vk::Format::eR8Unorm: case vk::Format::eR8Uint: case vk::Format::eR8Sint:
    case vk::Format::eR8Snorm: case vk::Format::eR8Srgb:
        return 1;
    case vk::Format::eR8G8Unorm: case vk::Format::eR16Unorm: case vk::Format::eR16Sfloat:
    case vk::Format::eR16Uint: case vk::Format::eR16Sint: case vk::Format::eR5G6B5UnormPack16:
    case vk::Format::eR4G4B4A4UnormPack16: case vk::Format::eR5G5B5A1UnormPack16:
    case vk::Format::eD16Unorm:
        return 2;
    case vk::Format::eR16G16B16A16Unorm: case vk::Format::eR16G16B16A16Sfloat:
    case vk::Format::eR16G16B16A16Uint: case vk::Format::eR16G16B16A16Sint:
    case vk::Format::eR16G16B16A16Snorm: case vk::Format::eR32G32Sfloat:
    case vk::Format::eR32G32Uint:
        return 8;
    case vk::Format::eR32G32B32A32Sfloat: case vk::Format::eR32G32B32A32Uint:
        return 16;
    default:
        return 4;
    }
}

/* Staging size for a copy of the whole image: never below the 4 B/px the analysis reads. */
std::size_t staging_bytes(vk::Format format, uint32_t width, uint32_t height) {
    return static_cast<std::size_t>(width) * height * std::max<std::size_t>(4, texel_bytes(format));
}

bool is_bgr_format(vk::Format format) {
    switch (format) {
    case vk::Format::eB8G8R8A8Unorm:
    case vk::Format::eB8G8R8A8Srgb:
    case vk::Format::eB8G8R8A8Uint:
    case vk::Format::eB8G8R8A8Sint:
    case vk::Format::eB8G8R8A8Snorm:
        return true;
    default:
        return false;
    }
}

bool analyze_and_dump_pixels(const void *mapped_data, vk::Format format, uint32_t width, uint32_t height,
                             const std::string &path, std::string &report, double *out_non_black_pct) {
    /* The staging buffer is host-visible, possibly uncached memory: a byte-at-a-time pass over it cost ~180 ms
     * for a 960x544 frame. One bulk copy first, then every pass reads ordinary memory (the long-run screenshots
     * and corruption dumps run on the presenting side, where 180 ms is a late audio buffer). */
    const std::vector<std::uint8_t> local(static_cast<const std::uint8_t *>(mapped_data),
                                          static_cast<const std::uint8_t *>(mapped_data) + static_cast<std::size_t>(width) * height * 4);
    const auto *const pixels = local.data();
    const bool is_bgr = is_bgr_format(format);
    const int r_idx = is_bgr ? 2 : 0;
    const int g_idx = 1;
    const int b_idx = is_bgr ? 0 : 2;

    std::size_t non_black = 0;
    std::uint64_t sum[3] = { 0, 0, 0 };
    std::uint8_t high[3] = { 0, 0, 0 };
    const std::size_t count = static_cast<std::size_t>(width) * height;

    for (std::size_t i = 0; i < count; i++) {
        const std::uint8_t *const pixel = pixels + i * 4;
        const std::uint8_t r = pixel[r_idx];
        const std::uint8_t g = pixel[g_idx];
        const std::uint8_t b = pixel[b_idx];

        sum[0] += r;
        sum[1] += g;
        sum[2] += b;

        high[0] = std::max(high[0], r);
        high[1] = std::max(high[1], g);
        high[2] = std::max(high[2], b);

        if (r > 8 || g > 8 || b > 8) {
            non_black++;
        }
    }

    const double total = count > 0 ? static_cast<double>(count) : 1.0;
    const double pct = 100.0 * static_cast<double>(non_black) / total;
    if (out_non_black_pct != nullptr) {
        *out_non_black_pct = pct;
    }

    char summary[512];
    std::snprintf(summary, sizeof summary, "%ux%u %s, %.2f%% of pixels non-black, mean RGB "
                                           "%.1f/%.1f/%.1f, max %u/%u/%u",
                  width, height, vk::to_string(format).c_str(),
                  pct, sum[0] / total, sum[1] / total, sum[2] / total,
                  high[0], high[1], high[2]);
    report = summary;

    if (path.size() > 4 && path.compare(path.size() - 4, 4, ".png") == 0) {
        std::vector<std::uint8_t> rgb(count * 3);
        for (std::size_t i = 0; i < count; i++) {
            const std::uint8_t *const pixel = pixels + i * 4;
            rgb[i * 3] = pixel[r_idx]; rgb[i * 3 + 1] = pixel[g_idx]; rgb[i * 3 + 2] = pixel[b_idx];
        }
        if (!write_png_rgb(path, rgb, width, height)) report += " (cannot write " + path + ")";
        return true;
    }
    if (!path.empty()) {
        std::FILE *file = std::fopen(path.c_str(), "wb");
        if (file == nullptr) {
            report += " (cannot write " + path + ")";
            return true;
        }
        std::fprintf(file, "P6\n%u %u\n255\n", width, height);
        for (std::size_t i = 0; i < count; i++) {
            const std::uint8_t *const pixel = pixels + i * 4;
            const std::uint8_t rgb[3] = { pixel[r_idx], pixel[g_idx], pixel[b_idx] };
            std::fwrite(rgb, 1, 3, file);
        }
        std::fclose(file);
    }
    return true;
}

bool measure_vk_image_internal(Session &session, vk::Image image, vk::Format format, uint32_t width, uint32_t height,
                               const std::string &path, std::string &report, double *out_non_black_pct) {
    if (!image) {
        report = "no image";
        return false;
    }
    if (width == 0 || height == 0) {
        report = "image extent is zero";
        return false;
    }
    auto *const vk_state = dynamic_cast<renderer::vulkan::VKState *>(session.renderer.get());
    if (vk_state == nullptr) {
        report = "not a Vulkan renderer";
        return false;
    }
    auto &state = *vk_state;
    const std::size_t bytes = staging_bytes(format, width, height);

    try {
        state.device.waitIdle();

        vkutil::Buffer staging(bytes);
        staging.init_buffer(vk::BufferUsageFlagBits::eTransferDst, vkutil::vma_mapped_alloc);
        const vk::CommandBuffer cmd = vkutil::create_single_time_command(state.device, state.general_command_pool);

        // Swapchain image is in ePresentSrcKHR after present.
        // Barrier to eTransferSrcOptimal for copy:
        vk::ImageMemoryBarrier barrier_to_src{
            .srcAccessMask = vk::AccessFlagBits::eMemoryRead,
            .dstAccessMask = vk::AccessFlagBits::eTransferRead,
            .oldLayout = vk::ImageLayout::ePresentSrcKHR,
            .newLayout = vk::ImageLayout::eTransferSrcOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = vkutil::color_subresource_range,
        };
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eBottomOfPipe,
                            vk::PipelineStageFlagBits::eTransfer,
                            vk::DependencyFlags(), {}, {}, barrier_to_src);

        const vk::BufferImageCopy region{
            .bufferOffset = 0,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 },
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { width, height, 1 },
        };
        cmd.copyImageToBuffer(image, vk::ImageLayout::eTransferSrcOptimal, staging.buffer, region);

        // Barrier back to ePresentSrcKHR:
        vk::ImageMemoryBarrier barrier_back{
            .srcAccessMask = vk::AccessFlagBits::eTransferRead,
            .dstAccessMask = vk::AccessFlagBits::eMemoryRead,
            .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
            .newLayout = vk::ImageLayout::ePresentSrcKHR,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = vkutil::color_subresource_range,
        };
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                            vk::PipelineStageFlagBits::eBottomOfPipe,
                            vk::DependencyFlags(), {}, {}, barrier_back);

        vkutil::end_single_time_command(state.device, state.general_queue, state.general_command_pool, cmd);
        state.device.waitIdle();
        state.allocator.invalidateAllocation(staging.allocation, 0, VK_WHOLE_SIZE);

        if (staging.mapped_data == nullptr) {
            report = "the staging buffer is not mapped";
            return false;
        }

        return analyze_and_dump_pixels(staging.mapped_data, format, width, height, path, report, out_non_black_pct);
    } catch (const std::exception &e) {
        report = std::string("Vulkan exception: ") + e.what();
        return false;
    }
}

} // namespace

bool measure_image(Session &session, const vkutil::Image *image, const std::string &path,
                   std::string &report, bool probe_clear) {
    if (image == nullptr || image->image == nullptr) {
        report = "no image";
        return false;
    }
    auto *const vk_state = dynamic_cast<renderer::vulkan::VKState *>(session.renderer.get());
    if (vk_state == nullptr) {
        report = "not a Vulkan renderer";
        return false;
    }
    auto &state = *vk_state;
    const std::uint32_t width = image->width;
    const std::uint32_t height = image->height;
    const std::size_t bytes = staging_bytes(image->format, width, height);

    vkutil::Buffer staging(bytes);
    staging.init_buffer(vk::BufferUsageFlagBits::eTransferDst, vkutil::vma_mapped_alloc);
    const vk::CommandBuffer cmd = vkutil::create_single_time_command(state.device, state.general_command_pool);
    const vk::ImageLayout layout = vkutil::get_underlying_layout(image->layout);
    if (probe_clear) {
        /* A self-test of this readback: paint the image a known colour first, so a "non-black"
         * reading proves the copy path rather than the renderer. */
        const vk::ClearColorValue probe{ std::array<float, 4>({ 1.0f, 0.5f, 0.25f, 1.0f }) };
        cmd.clearColorImage(image->image, layout, probe, vkutil::color_subresource_range);
        std::printf("replay: probe: cleared the colour image to a known colour before reading it\n");
    }
    const vk::BufferImageCopy region{
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { width, height, 1 },
    };
    cmd.copyImageToBuffer(image->image, layout, staging.buffer, region);
    vkutil::end_single_time_command(state.device, state.general_queue, state.general_command_pool, cmd);
    state.device.waitIdle();
    state.allocator.invalidateAllocation(staging.allocation, 0, VK_WHOLE_SIZE);
    if (staging.mapped_data == nullptr) {
        report = "the staging buffer is not mapped";
        return false;
    }

    return analyze_and_dump_pixels(staging.mapped_data, image->format, width, height, path, report, nullptr);
}

bool hash_image(Session &session, const vkutil::Image *image, std::uint64_t &hash,
                std::uint32_t &centre_rgba, std::string &report) {
    if (image == nullptr || image->image == nullptr) {
        report = "no image";
        return false;
    }
    auto *const vk_state = dynamic_cast<renderer::vulkan::VKState *>(session.renderer.get());
    if (vk_state == nullptr) {
        report = "not a Vulkan renderer";
        return false;
    }
    auto &state = *vk_state;
    const std::uint32_t width = image->width;
    const std::uint32_t height = image->height;
    const std::size_t bytes = static_cast<std::size_t>(width) * height * 4; /* what is hashed */
    vkutil::Buffer staging(staging_bytes(image->format, width, height));
    staging.init_buffer(vk::BufferUsageFlagBits::eTransferDst, vkutil::vma_mapped_alloc);
    const vk::CommandBuffer cmd = vkutil::create_single_time_command(state.device, state.general_command_pool);
    const vk::ImageLayout layout = vkutil::get_underlying_layout(image->layout);
    const vk::BufferImageCopy region{
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { width, height, 1 },
    };
    cmd.copyImageToBuffer(image->image, layout, staging.buffer, region);
    vkutil::end_single_time_command(state.device, state.general_queue, state.general_command_pool, cmd);
    state.device.waitIdle();
    state.allocator.invalidateAllocation(staging.allocation, 0, VK_WHOLE_SIZE);
    if (staging.mapped_data == nullptr) {
        report = "the staging buffer is not mapped";
        return false;
    }
    const std::size_t count = static_cast<std::size_t>(width) * height;
    std::vector<std::uint8_t> rgba;
    const std::uint8_t *data = static_cast<const std::uint8_t *>(staging.mapped_data);
    if (is_bgr_format(image->format)) {
        /* Normalise to R,G,B,A byte order so the hash does not depend on the image's format. */
        rgba.resize(bytes);
        for (std::size_t i = 0; i < count; i++) {
            rgba[i * 4 + 0] = data[i * 4 + 2];
            rgba[i * 4 + 1] = data[i * 4 + 1];
            rgba[i * 4 + 2] = data[i * 4 + 0];
            rgba[i * 4 + 3] = data[i * 4 + 3];
        }
        data = rgba.data();
    }
    hash = XXH64(data, bytes, 0);
    const std::uint8_t *const c = data + (static_cast<std::size_t>(height / 2) * width + width / 2) * 4;
    centre_rgba = (std::uint32_t(c[0]) << 24) | (std::uint32_t(c[1]) << 16) | (std::uint32_t(c[2]) << 8) | c[3];
    char buf[64];
    std::snprintf(buf, sizeof buf, "%ux%u", width, height);
    report = buf;
    return true;
}

void wait_device_idle(Session &session) {
    if (auto *const vk_state = dynamic_cast<renderer::vulkan::VKState *>(session.renderer.get())) {
        vk_state->device.waitIdle();
    }
}

const vkutil::Image *current_colour_image(renderer::Context *context) {
    auto *const vk_context = dynamic_cast<renderer::vulkan::VKContext *>(context);
    if (vk_context == nullptr || vk_context->current_render_target == nullptr) {
        return nullptr;
    }
    if (vk_context->current_color_base_image != nullptr) {
        return vk_context->current_color_base_image;
    }
    return &reinterpret_cast<renderer::vulkan::VKRenderTarget *>(vk_context->current_render_target)->color;
}

bool dump_colour_target(Session &session, renderer::Context *context, const std::string &path,
                        std::string &report, bool probe_clear) {
    return measure_image(session, current_colour_image(context), path, report, probe_clear);
}

bool measure_vk_image(Session &session, vk::Image image, vk::Format format, uint32_t width, uint32_t height,
                      const std::string &path, std::string &report) {
    return measure_vk_image_internal(session, image, format, width, height, path, report, nullptr);
}

static std::atomic<int> g_last_presented_swap_idx{-1};
int last_presented_swapchain_index() { return g_last_presented_swap_idx.load(std::memory_order_acquire); }
void set_last_presented_swapchain_index(int idx) { g_last_presented_swap_idx.store(idx, std::memory_order_release); }

bool measure_swapchain(Session &session, const std::string *path_prefix, std::string &report, const char *extension,
                       int only_index) {
    auto *const vk_state = dynamic_cast<renderer::vulkan::VKState *>(session.renderer.get());
    if (vk_state == nullptr) {
        report = "not a Vulkan renderer";
        return false;
    }
    const auto &swapchain_images = vk_state->screen_renderer.swapchain_images;
    if (swapchain_images.empty()) {
        report = "swapchain absent or empty";
        return false;
    }
    const vk::Format format = vk_state->screen_renderer.surface_format.format;
    const uint32_t width = vk_state->screen_renderer.extent.width;
    const uint32_t height = vk_state->screen_renderer.extent.height;
    if (width == 0 || height == 0) {
        report = "swapchain extent is zero";
        return false;
    }

    double best_pct = -1.0;
    std::string best_report;
    bool any_success = false;
    std::string first_error;

    size_t first = 0, last = swapchain_images.size();
    if (only_index >= 0 && static_cast<size_t>(only_index) < swapchain_images.size()) {
        first = static_cast<size_t>(only_index);
        last = first + 1;
    }
    for (size_t i = first; i < last; ++i) {
        const std::string img_path = (path_prefix != nullptr && !path_prefix->empty())
            ? (*path_prefix + ".swap" + std::to_string(i) + extension)
            : std::string();
        std::string img_report;
        double pct = 0.0;
        if (measure_vk_image_internal(session, swapchain_images[i], format, width, height, img_path, img_report, &pct)) {
            any_success = true;
            if (pct > best_pct || best_pct < 0.0) {
                best_pct = pct;
                best_report = img_report;
            }
        } else {
            if (first_error.empty()) {
                first_error = img_report;
            }
        }
    }

    if (!any_success) {
        report = "failed to measure swapchain images: " + first_error;
        return false;
    }

    report = (last - first == 1)
        ? best_report + " (presented slot " + std::to_string(first) + ")"
        : best_report + " (best of " + std::to_string(swapchain_images.size()) + ")";
    return true;
}

} // namespace port
