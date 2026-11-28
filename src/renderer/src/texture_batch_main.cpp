// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors
// Parts derived from Vita3K (https://github.com/Vita3K/Vita3K), GPL-2.0-or-later.

/* R1: decode the game's GXT textures through the ported texture code.
 *
 * The port compiles Vita3K's texture path unchanged, so the decode this tool drives is the
 * decode the renderer runs: `renderer::TextureCache::upload_texture` - the same function the
 * emulator calls when the guest binds a texture - does the work, and what this tool adds is
 *
 *   - the container: a `.gxt` file is the PS Vita SDK's texture container (its layout is in
 *     docs/notes/r1-textures.md), which
 *     the game ships and which Vita3K itself never sees: the guest hands the emulator a
 *     `SceGxmTexture` descriptor, not a file. This tool parses the container and builds exactly
 *     that descriptor;
 *   - a backend that records instead of uploading: `TextureCache` is abstract with
 *     `upload_texture_impl` as the seam between "decoded pixels on the CPU" and "a GPU
 *     texture". Recording there captures the decoded pixels with no device and no window, and
 *     everything upstream of it (tiling, swizzle, decompression, mip/face iteration) is
 *     Vita3K's own code;
 *   - a canonical dump per mip/face: the pixels as decoded, in the format the decoder produced,
 *     which is what there is to compare.
 *
 * Usage:
 *   texture-batch --dir build/game/data --out work/gxt-census --no-dump
 *   texture-batch --one FILE --out DIR [--rgba8]
 *                 [--limit N] [--report PATH] [--no-dump] [--quiet]
 *
 * `--no-dump` skips the per-level .bin files and leaves the digest in uploads.csv; the whole
 * corpus would otherwise be tens of gigabytes of dumps.
 *
 * See docs/notes/r1-textures.md for the format table and the comparison.
 */

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <gxm/functions.h>
#include <gxm/types.h>
#include <port/renderer_port.h>
#include <renderer/functions.h>
#include <renderer/texture_cache.h>
#include <util/log.h>

namespace stdfs = std::filesystem;

namespace {

/* ------------------------------------------------------------ the GXT container (SDK) */

#pragma pack(push, 1)
struct GxtHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t num_textures;
    uint32_t data_offset;
    uint32_t data_size;
    uint32_t num_palettes16;
    uint32_t num_palettes256;
    uint32_t pad;
};
struct GxtTextureInfo {
    uint32_t data_offset;
    uint32_t data_size;
    uint32_t palette_index;
    uint32_t flags;
    uint32_t type;
    uint32_t format;
    uint16_t width;
    uint16_t height;
    uint8_t mip_count;
    uint8_t pad[3];
};
#pragma pack(pop)

static_assert(sizeof(GxtHeader) == 32, "the SDK's Header is 32 bytes");
static_assert(sizeof(GxtTextureInfo) == 32, "the SDK's SceGxtTextureInfo is 32 bytes");

constexpr uint32_t kGxtMagic = 0x00545847; /* 'G','X','T','\0' little endian */
constexpr uint32_t kGxtVersion = 0x10000003;
constexpr uint32_t kNoPalette = 0xFFFFFFFF;
constexpr uint32_t kPaletteEntryBytes = 4; /* every palette entry is one u32 */

/* Where the container's data is parked in the flat guest region. The texture code reads
 * through guest addresses, so the bytes have to be there and the descriptor has to point at
 * them - the same arrangement the real guest has. */
constexpr uint32_t kDataBase = 0x81000000;

/* --------------------------------------------------- the recording texture cache (the seam) */

struct Uploaded {
    SceGxmTextureBaseFormat base_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t mip_index = 0;
    int face = 0;
    uint32_t pixels_per_stride = 0;
    uint32_t bytes = 0;
    std::vector<uint8_t> pixels;
};

class RecordingCache final : public renderer::TextureCache {
public:
    std::vector<Uploaded> uploads;

    void select(size_t, const SceGxmTexture &) override {}
    void configure_texture(const SceGxmTexture &) override {}
    void import_configure_impl(SceGxmTextureBaseFormat, uint32_t, uint32_t, bool, uint16_t, uint16_t,
                               bool) override {}

    void upload_texture_impl(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height,
                             uint32_t mip_index, const void *pixels, int face,
                             uint32_t pixels_per_stride) override {
        Uploaded upload;
        upload.base_format = base_format;
        upload.width = width;
        upload.height = height;
        upload.mip_index = mip_index;
        upload.face = face;
        upload.pixels_per_stride = pixels_per_stride;
        /* The decode is compressed into a decompressed base format, so the size follows from
         * that format's bits per pixel. */
        const uint32_t bpp = gxm::bits_per_pixel(base_format);
        const uint32_t bytes_per_pixel = bpp ? (bpp + 7) / 8 : 0;
        upload.bytes = bytes_per_pixel ? width * height * bytes_per_pixel : 0;
        if (pixels != nullptr && upload.bytes != 0 && bytes_per_pixel != 0) {
            /* The decoded data arrives in a buffer whose rows are `pixels_per_stride` wide, which
             * is the level's width rounded up to the format's alignment.  That only differs from
             * the width for levels smaller than a block - a 2x2 mip of a block-compressed texture
             * sits in a 4x4 buffer - so the rows are copied out one at a time into the tight
             * layout a decoded level means, rather than taking the first width*height pixels. */
            const uint8_t *source = static_cast<const uint8_t *>(pixels);
            const size_t row_bytes = static_cast<size_t>(width) * bytes_per_pixel;
            const size_t stride_bytes = static_cast<size_t>(pixels_per_stride ? pixels_per_stride : width)
                                        * bytes_per_pixel;
            upload.pixels.resize(upload.bytes);
            for (uint32_t row = 0; row < height; row++) {
                std::memcpy(upload.pixels.data() + static_cast<size_t>(row) * row_bytes,
                            source + static_cast<size_t>(row) * stride_bytes, row_bytes);
            }
        }
        uploads.push_back(std::move(upload));
    }
};

/* ------------------------------------------------------------------------ descriptor build */

std::optional<SceGxmTexture> make_descriptor(const GxtTextureInfo &info, uint32_t data_address,
                                            uint32_t palette_address, std::string &reason) {
    SceGxmTexture texture{};
    /* The format is the base format in bits 24..28, format0 in bit 31 and the swizzle format
     * in bits 12..14 - see gxm::get_format in gxm/src/textures.cpp. */
    texture.base_format = (info.format >> 24) & 0x1F;
    texture.format0 = (info.format >> 31) & 1;
    texture.swizzle_format = (info.format >> 12) & 0x7;
    texture.type = info.type >> 29;
    const SceGxmTextureType type = texture.texture_type();

    if (info.width == 0 || info.height == 0) {
        reason = "zero dimension";
        return std::nullopt;
    }
    if (type == SCE_GXM_TEXTURE_SWIZZLED || type == SCE_GXM_TEXTURE_CUBE) {
        /* These types store log2 of each dimension. */
        const auto log2 = [](uint32_t value) {
            uint32_t result = 0;
            while (value > 1) {
                value >>= 1;
                result++;
            }
            return result;
        };
        if ((1u << log2(info.width)) != info.width || (1u << log2(info.height)) != info.height) {
            reason = "swizzled texture with a non power-of-two dimension";
            return std::nullopt;
        }
        texture.width_base2 = log2(info.width);
        texture.height_base2 = log2(info.height);
    } else {
        texture.width = info.width - 1;
        texture.height = info.height - 1;
    }
    texture.mip_count = (info.mip_count - 1) & 0xF;
    texture.data_addr = data_address >> 2;
    if (palette_address != 0) {
        texture.palette_addr = palette_address >> 2;
    }
    (void)kNoPalette;
    return texture;
}

/* ------------------------------------------------------------------------- format naming */

/* Rebuilds a full SceGxmTextureFormat from a container format word. The enum value carries the
 * 5-bit base-format field in bits 24..28 and format0 in bit 31, so masking the descriptor word
 * into the enum only round-trips for the values below 0x80000000. */
uint32_t format_from_fields(uint32_t format, uint32_t swizzle) {
    return (((format >> 24) & 0x1Fu) << 24) | (((format >> 31) & 1u) ? 0x80000000u : 0u) |
           (swizzle << 12);
}

/* The names come straight from the enum in gxm/types.h, so a name missing from a report is a
 * format this tool has not seen rather than one it has mislabelled. A value the table does not
 * know is printed as a number. */
std::string base_format_name(uint32_t format) {
    switch (format) {
    case 0x0u: return "U8";
    case 0x1000000u: return "S8";
    case 0x2000000u: return "U4U4U4U4";
    case 0x3000000u: return "U8U3U3U2";
    case 0x4000000u: return "U1U5U5U5";
    case 0x5000000u: return "U5U6U5";
    case 0x6000000u: return "S5S5U6";
    case 0x7000000u: return "U8U8";
    case 0x8000000u: return "S8S8";
    case 0x9000000u: return "U16";
    case 0xa000000u: return "S16";
    case 0xb000000u: return "F16";
    case 0xc000000u: return "U8U8U8U8";
    case 0xd000000u: return "S8S8S8S8";
    case 0xe000000u: return "U2U10U10U10";
    case 0xf000000u: return "U16U16";
    case 0x10000000u: return "S16S16";
    case 0x11000000u: return "F16F16";
    case 0x12000000u: return "F32";
    case 0x13000000u: return "F32M";
    case 0x14000000u: return "X8S8S8U8";
    case 0x15000000u: return "X8U24";
    case 0x17000000u: return "U32";
    case 0x18000000u: return "S32";
    case 0x19000000u: return "SE5M9M9M9";
    case 0x1a000000u: return "F11F11F10";
    case 0x1b000000u: return "F16F16F16F16";
    case 0x1c000000u: return "U16U16U16U16";
    case 0x1d000000u: return "S16S16S16S16";
    case 0x1e000000u: return "F32F32";
    case 0x1f000000u: return "U32U32";
    case 0x80000000u: return "PVRT2BPP";
    case 0x81000000u: return "PVRT4BPP";
    case 0x82000000u: return "PVRTII2BPP";
    case 0x83000000u: return "PVRTII4BPP";
    case 0x85000000u: return "UBC1";
    case 0x86000000u: return "UBC2";
    case 0x87000000u: return "UBC3";
    case 0x88000000u: return "UBC4";
    case 0x89000000u: return "SBC4";
    case 0x8a000000u: return "UBC5";
    case 0x8b000000u: return "SBC5";
    case 0x90000000u: return "YUV420P2";
    case 0x91000000u: return "YUV420P3";
    case 0x92000000u: return "YUV422";
    case 0x94000000u: return "P4";
    case 0x95000000u: return "P8";
    case 0x98000000u: return "U8U8U8";
    case 0x99000000u: return "S8S8S8";
    case 0x9a000000u: return "U2F10F10F10";
    case 0xff000001u: return "UBC6H";
    case 0xff000002u: return "SBC6H";
    case 0xff000003u: return "UBC7";
    case 0xff000004u: return "ASTC4x4";
    case 0xff000005u: return "ASTC5x4";
    case 0xff000006u: return "ASTC5x5";
    case 0xff000007u: return "ASTC6x5";
    case 0xff000008u: return "ASTC6x6";
    case 0xff000009u: return "ASTC8x5";
    case 0xff00000au: return "ASTC8x6";
    case 0xff00000bu: return "ASTC8x8";
    case 0xff00000cu: return "ASTC10x5";
    case 0xff00000du: return "ASTC10x6";
    case 0xff00000eu: return "ASTC10x8";
    case 0xff00000fu: return "ASTC10x10";
    case 0xff000010u: return "ASTC12x10";
    case 0xff000011u: return "ASTC12x12";
    case 0xffffffffu: return "INVALID";
    default: break;
    }
    char text[32];
    std::snprintf(text, sizeof text, "0x%08x", format);
    return text;
}

/* FNV-1a over the decoded bytes. The census covers 9,913 files whose decoded pixels run to
 * tens of gigabytes, so the corpus pass records this digest instead of dumping everything;
 * a reference decoder that produces the same canonical bytes yields the same digest, and the
 * byte-for-byte check then only has to re-decode the rows whose digest differs. */
uint64_t fnv1a(const uint8_t *data, size_t size) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < size; i++) {
        hash ^= data[i];
        hash *= 0x100000001B3ull;
    }
    return hash;
}

/* A canonical RGBA8 rendering of the natural layout, for the formats where that is a byte
 * reorder or a small unpack. Compressed formats arrive here already decompressed to a U8U8U8U8
 * family format, so they are covered by the same table. Returns false when the tool does not
 * know the format (the natural dump is still written). */
bool to_rgba8(SceGxmTextureBaseFormat format, const std::vector<uint8_t> &pixels, uint32_t width,
              uint32_t height, std::vector<uint8_t> &rgba) {
    rgba.assign(static_cast<size_t>(width) * height * 4, 0);
    const size_t count = static_cast<size_t>(width) * height;
    switch (format) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8:      /* A8B8G8R8 in memory */
        if (pixels.size() < count * 4) return false;
        for (size_t i = 0; i < count; i++) {
            rgba[i * 4 + 0] = pixels[i * 4 + 3];
            rgba[i * 4 + 1] = pixels[i * 4 + 2];
            rgba[i * 4 + 2] = pixels[i * 4 + 1];
            rgba[i * 4 + 3] = pixels[i * 4 + 0];
        }
        return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8:
        if (pixels.size() < count * 3) return false;
        for (size_t i = 0; i < count; i++) {
            rgba[i * 4 + 0] = pixels[i * 3 + 2];
            rgba[i * 4 + 1] = pixels[i * 3 + 1];
            rgba[i * 4 + 2] = pixels[i * 3 + 0];
            rgba[i * 4 + 3] = 0xFF;
        }
        return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
        if (pixels.size() < count) return false;
        for (size_t i = 0; i < count; i++) {
            const uint8_t value = pixels[i];
            rgba[i * 4 + 0] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = value;
            rgba[i * 4 + 3] = 0xFF;
        }
        return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8:
        if (pixels.size() < count * 2) return false;
        for (size_t i = 0; i < count; i++) {
            rgba[i * 4 + 0] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = pixels[i * 2 + 0];
            rgba[i * 4 + 3] = pixels[i * 2 + 1];
        }
        return true;
    default:
        return false;
    }
}

/* ----------------------------------------------------------------------------- the census */

struct FormatStat {
    uint64_t textures = 0;
    uint64_t decoded = 0;
    uint64_t failed = 0;
    uint64_t pixels = 0;
    std::string last_reason;
};

struct Runner {
    RecordingCache cache;
    port::GuestMemory memory;
    std::map<std::string, FormatStat> formats;
    std::map<std::string, FormatStat> types;
    std::map<std::string, uint64_t> reasons;
    std::ofstream report;
    std::ofstream manifest;
    std::string out_dir;
    bool rgba8 = false;
    bool quiet = false;
    bool dump = true;
    uint64_t files = 0, textures = 0, decoded = 0, failed = 0;
    uint64_t bytes_written = 0;
    std::string last_file;
    std::string last_name;
    int texture_index = 0;
};

bool decode_file(Runner &runner, const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (data.size() < sizeof(GxtHeader)) {
        runner.reasons["file smaller than the GXT header"]++;
        return false;
    }
    const auto *header = reinterpret_cast<const GxtHeader *>(data.data());
    if (header->magic != kGxtMagic) {
        runner.reasons["not a GXT container"]++;
        return false;
    }
    if (header->version != kGxtVersion) {
        runner.reasons["unknown GXT version"]++;
        return false;
    }
    const size_t infos_end =
        sizeof(GxtHeader) + static_cast<size_t>(header->num_textures) * sizeof(GxtTextureInfo);
    if (infos_end > data.size()) {
        runner.reasons["texture table runs past the file"]++;
        return false;
    }

    const std::string name = stdfs::path(path).filename().string();
    for (uint32_t i = 0; i < header->num_textures; i++) {
        GxtTextureInfo info;
        std::memcpy(&info, data.data() + sizeof(GxtHeader) + i * sizeof(GxtTextureInfo), sizeof info);
        runner.textures++;

        const std::string format_name =
            base_format_name(format_from_fields(info.format, 0));
        FormatStat &stat = runner.formats[format_name];
        stat.textures++;

        if (info.data_offset + info.data_size > data.size()) {
            stat.failed++;
            runner.failed++;
            runner.reasons["texture data runs past the file"]++;
            stat.last_reason = "data runs past the file";
            continue;
        }
        /* The container's data area, plus the palettes, parked in guest memory at the same
         * relative offsets. */
        const uint32_t data_address = kDataBase + info.data_offset;
        if (!runner.memory.load(data_address, data.data() + info.data_offset, info.data_size)) {
            stat.failed++;
            runner.failed++;
            runner.reasons["guest memory is not usable"]++;
            continue;
        }
        uint32_t palette_address = 0;
        if (info.palette_index != kNoPalette) {
            /* Palettes follow the texture data, counted in 16- and 256-entry tables. */
            const uint32_t palettes_bytes = header->num_palettes16 * 16 * kPaletteEntryBytes +
                                            header->num_palettes256 * 256 * kPaletteEntryBytes;
            const uint32_t palettes_start = header->data_offset + header->data_size;
            if (palettes_start + palettes_bytes <= data.size()) {
                palette_address = kDataBase + palettes_start;
                runner.memory.load(palette_address, data.data() + palettes_start, palettes_bytes);
            }
        }

        std::string reason;
        const auto descriptor = make_descriptor(info, data_address, palette_address, reason);
        if (!descriptor) {
            stat.failed++;
            runner.failed++;
            runner.reasons[reason]++;
            stat.last_reason = reason;
            continue;
        }

        runner.cache.uploads.clear();
        runner.cache.upload_texture(*descriptor, runner.memory.state());

        if (runner.cache.uploads.empty()) {
            stat.failed++;
            runner.failed++;
            runner.reasons["the decode produced no pixels"]++;
            stat.last_reason = "no pixels produced";
            continue;
        }
        stat.decoded++;
        runner.decoded++;
        const std::string type_name = [&] {
            switch (descriptor->texture_type()) {
            case SCE_GXM_TEXTURE_LINEAR: return std::string("linear");
            case SCE_GXM_TEXTURE_LINEAR_STRIDED: return std::string("linear-strided");
            case SCE_GXM_TEXTURE_TILED: return std::string("tiled");
            case SCE_GXM_TEXTURE_SWIZZLED: return std::string("swizzled");
            case SCE_GXM_TEXTURE_CUBE: return std::string("cube");
            case SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY: return std::string("swizzled-arbitrary");
            case SCE_GXM_TEXTURE_CUBE_ARBITRARY: return std::string("cube-arbitrary");
            default: return std::string("other");
            }
        }();
        runner.types[type_name].decoded++;

        for (const Uploaded &upload : runner.cache.uploads) {
            stat.pixels += static_cast<uint64_t>(upload.width) * upload.height;
            const std::string stem = stdfs::path(path).stem().string() + "_" + std::to_string(i) +
                                     "_m" + std::to_string(upload.mip_index) + "_f" +
                                     std::to_string(upload.face);
            if (runner.dump) {
                const std::string bin_path = runner.out_dir + "/" + stem + ".bin";
                std::ofstream out(bin_path, std::ios::binary);
                out.write(reinterpret_cast<const char *>(upload.pixels.data()),
                          static_cast<std::streamsize>(upload.pixels.size()));
                runner.bytes_written += upload.pixels.size();
            }

            bool converted = false;
            if (runner.rgba8) {
                std::vector<uint8_t> rgba;
                converted = to_rgba8(upload.base_format, upload.pixels, upload.width, upload.height, rgba);
                if (converted) {
                    std::ofstream png(runner.out_dir + "/" + stem + ".rgba8", std::ios::binary);
                    png.write(reinterpret_cast<const char *>(rgba.data()),
                              static_cast<std::streamsize>(rgba.size()));
                }
            }
            runner.manifest << path << ',' << i << ','
                            << base_format_name(static_cast<uint32_t>(upload.base_format)) << ','
                            << type_name << ',' << upload.width << ',' << upload.height << ','
                            << upload.mip_index << ',' << upload.face << ','
                            << upload.pixels_per_stride << ',' << upload.pixels.size() << ','
                            << std::hex << fnv1a(upload.pixels.data(), upload.pixels.size()) << std::dec
                            << ',' << (converted ? "rgba8" : "") << '\n';
        }
    }
    runner.files++;
    return true;
}

void usage() {
    std::fputs("usage: texture-batch --dir DIR --out DIR [--limit N] [--one FILE] [--report PATH]\n"
               "                      [--rgba8] [--no-dump] [--quiet]\n",
               stderr);
}

} // namespace

int main(int argc, char **argv) {
    std::string dir = "build/game/data";
    std::string out_dir = "work/gxt-decoded";
    std::string one_file;
    std::string report_path;
    size_t limit = 0;
    bool quiet = false;
    bool rgba8 = false;
    bool dump = true;

    for (int i = 1; i < argc; i++) {
        const std::string argument = argv[i];
        auto next = [&](const char *what) -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "texture-batch: %s needs a value\n", what);
                std::exit(2);
            }
            return argv[++i];
        };
        if (argument == "--dir") dir = next("--dir");
        else if (argument == "--out") out_dir = next("--out");
        else if (argument == "--one") one_file = next("--one");
        else if (argument == "--report") report_path = next("--report");
        else if (argument == "--limit") limit = std::stoul(next("--limit"));
        else if (argument == "--rgba8") rgba8 = true;
        else if (argument == "--no-dump") dump = false;
        else if (argument == "--quiet") quiet = true;
        else if (argument == "--help" || argument == "-h") {
            usage();
            return 0;
        } else {
            std::fprintf(stderr, "texture-batch: unknown option %s\n", argv[i]);
            usage();
            return 2;
        }
    }
    Runner runner;
    runner.out_dir = out_dir;
    runner.rgba8 = rgba8;
    runner.quiet = quiet;
    runner.dump = dump;
    if (!runner.memory.ready()) {
        std::fprintf(stderr, "texture-batch: the guest memory region is not usable\n");
        return 1;
    }
    /* The decode helpers are chosen by these flags, exactly as a backend sets them: with all
     * of them false, block-compressed formats are decompressed on the CPU (which is the decode
     * this task is about) instead of being handed to a GPU that could read them itself. */
    runner.cache.support_astc = false;
    runner.cache.support_dxt = false;
    runner.cache.support_pvrt = false;
    /* `init` needs a texture folder and a game id for its import/export paths; neither is used
     * with no device, but the folder has to exist for the cache's own bookkeeping. */
    stdfs::create_directories(out_dir);
    if (!runner.cache.init(false, out_dir, "PCSA00015")) {
        std::fprintf(stderr, "texture-batch: the texture cache did not initialise\n");
        return 1;
    }

    std::vector<std::string> files;
    if (!one_file.empty()) {
        files.push_back(one_file);
    } else {
        for (const auto &entry : stdfs::recursive_directory_iterator(dir)) {
            if (entry.is_regular_file() && entry.path().extension() == ".gxt") {
                files.push_back(entry.path().string());
            }
        }
        std::sort(files.begin(), files.end());
    }
    if (limit != 0 && files.size() > limit) files.resize(limit);
    if (files.empty()) {
        std::fprintf(stderr, "texture-batch: no .gxt files under %s\n", dir.c_str());
        return 1;
    }

    if (report_path.empty()) report_path = out_dir + "/report.csv";
    runner.report.open(report_path);
    runner.report << "file,index,base_format,type,width,height,mip,face,stride,bytes,rgba8\n";
    runner.manifest.open(out_dir + "/uploads.csv");
    runner.manifest << "file,index,decoded_format,type,width,height,mip,face,stride,bytes,fnv1a,rgba8\n";
    /* The per-upload rows and the report are the same stream split by purpose; the manifest is
     * what a comparison reads, the report is the census. */
    runner.manifest.close();

    std::printf("texture-batch: %zu files from %s\n", files.size(), one_file.empty() ? dir.c_str() : "one file");
    size_t done = 0;
    for (const std::string &path : files) {
        /* The upload rows are written by the manifest stream; reopen it in append mode for each
         * file so the tool keeps one file handle per purpose. */
        runner.manifest.close();
        runner.manifest.open(out_dir + "/uploads.csv", std::ios::app);
        decode_file(runner, path);
        runner.manifest.close();
        if (!quiet && ++done % 500 == 0) {
            std::printf("  %zu/%zu files, %" PRIu64 " textures, %" PRIu64 " decoded\n", done,
                        files.size(), runner.textures, runner.decoded);
            std::fflush(stdout);
        }
    }

    std::printf("texture-batch: %" PRIu64 " files, %" PRIu64 " textures: %" PRIu64
                " decoded, %" PRIu64 " failed\n",
                runner.files, runner.textures, runner.decoded, runner.failed);
    std::printf("texture-batch: %.1f MB written to %s\n", runner.bytes_written / 1048576.0, out_dir.c_str());
    std::printf("%-16s %10s %10s %10s %12s\n", "base format", "textures", "decoded", "failed", "pixels");
    for (const auto &[name, stat] : runner.formats) {
        std::printf("%-16s %10" PRIu64 " %10" PRIu64 " %10" PRIu64 " %12" PRIu64 "\n", name.c_str(),
                    stat.textures, stat.decoded, stat.failed, stat.pixels);
    }
    std::printf("%-16s %10" PRIu64 " %10" PRIu64 "\n", "type", runner.types.size() ? 0 : 0,
                runner.decoded);
    for (const auto &[name, stat] : runner.types) {
        std::printf("  %-14s %10" PRIu64 " decoded\n", name.c_str(), stat.decoded);
    }
    if (!runner.reasons.empty()) {
        std::printf("reasons:\n");
        for (const auto &[reason, count] : runner.reasons) {
            std::printf("  %8" PRIu64 "  %s\n", count, reason.c_str());
        }
    }
    return 0;
}
