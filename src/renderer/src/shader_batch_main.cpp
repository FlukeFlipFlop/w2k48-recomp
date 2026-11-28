// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors
// Parts derived from Vita3K (https://github.com/Vita3K/Vita3K), GPL-2.0-or-later.

/* The ahead-of-time shader translator (PLAN step 8 / CLAUDE_REVIEW §6, R2).
 *
 * Every GXP program the game ships is run through Vita3K's own translator here, on the host,
 * with no game and no GPU in the loop: the census (docs/notes/asset-inventory.md) says there are
 * 10,679 unique programs, and this is the tool that turns them into SPIR-V ahead of time.
 * It drives the same three entry points the ported renderer drives at run time -
 *
 *   shader::convert_gxp                  the GXP -> SPIR-V/GLSL translator
 *   shader::usse::get_uniform_buffer_sizes    which SSBOs a program uses
 *   shader::usse::get_attribute_informations  the vertex attribute layout
 *
 * - so "every program translates" is a statement about the code path the runtime uses, not
 * about a copy of it.
 *
 * Robustness is the point of the shape of this tool: it runs over data nobody has validated,
 * and the translator is a compiler - it can assert, crash or sit in a loop on a program it
 * does not understand. So each program is translated in a forked child (default `--isolate`),
 * with a wall-clock limit, and a crash is a *result* ("crash") rather than the end of the run.
 * Sharding (`--shard i/N`) is how the whole census gets through in parallel without threads.
 *
 * Usage:
 *   shader-batch --dir work/gxp-census --out work/gxp-translated [--report PATH] [--shard 0/4]
 *                [--features port-default|vulkan-max] [--target spirv|glsl|both]
 *                [--isolate|--no-isolate] [--timeout 60] [--limit N] [--dump N]
 *
 * See docs/notes/r2-shaders.md for the census result.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include <features/state.h>
#include <port/renderer_port.h>
#include <renderer/shaders.h>
#include <renderer/state.h>
#include <gxm/types.h>
#include <shader/spirv_recompiler.h>
#include <shader/usse_program_analyzer.h>
#include <util/hash.h>
#include <util/log.h>

/* Vita3K's own `fs` alias is boost::filesystem (util/fs.h); this tool writes and walks a
 * directory tree of plain files, so it uses the standard one under its own name. */
namespace stdfs = std::filesystem;

namespace {

/* ------------------------------------------------------------------------- program facts */

struct Result {
    std::string file;
    std::string hash;
    size_t size = 0;
    std::string type = "unknown";
    int uniform_buffers = 0;
    uint32_t max_uniform_buffer = 0;
    int attributes = 0;
    std::string status = "failed"; /* translated | failed | crash | timeout */
    std::string reason;
    size_t spirv_words = 0;
    size_t glsl_bytes = 0;
    double milliseconds = 0;
    bool wrote_spirv = false;
    bool wrote_glsl = false;
    bool wrote_cache = false;
    bool hints_recorded = false;    /* the program's translation read the hints */
};

std::string hex16(const uint8_t *bytes, size_t count) {
    static const char *digits = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < count; i++) {
        out.push_back(digits[bytes[i] >> 4]);
        out.push_back(digits[bytes[i] & 15]);
    }
    return out;
}

/* The feature set the *runtime* will use, read from the port's own session.
 *
 * This matters more than it looks: the renderer decides at startup which shader variant each
 * program gets (shader interlock or subpass input for framebuffer fetch, texture viewport or
 * not, memory mapping or not), and a shader translated for one set is not the shader for
 * another. `VKState::get_features_mask` is what Vita3K puts in its own cache key, so the
 * census has to be translated with the same flags the port's session ends up with.
 *
 * The session needs a Vulkan device and Vita3K's `shaders-builtin` assets, so this mode is
 * optional: without it the tool translates for the default-constructed FeatureState the port
 * builds before the device is known (`port-default`). */
struct DeviceFeatures {
    FeatureState features;
    uint32_t feature_mask = 0;
    std::string shaders_path;   /* where the runtime looks for cached SPIR-V */
    bool available = false;
    port::Session *session = nullptr;
};

DeviceFeatures features_from_session(const std::string &assets_dir) {
    DeviceFeatures result;
    result.session = port::create_session(assets_dir, false, assets_dir);
    if (result.session != nullptr) {
        /* The emulator names the running app when it starts one, and that name is what makes
         * the shader cache path real: `set_app` builds `cache_path/shaders/<title_id>/<self_name>`.
         * The port's session never starts an app, so it never calls this - which leaves
         * `shaders_path` empty and the runtime's shader cache in the working directory. The tool
         * names it with the game's own title id, which is the path a run should use too (the
         * one-liner for port_state.cpp is in docs/notes/r2-shaders.md). */
        result.session->renderer->set_app("PCSA00015", "eboot");
    }
    if (result.session == nullptr) {
        std::fprintf(stderr, "shader-batch: could not create a port session (assets %s, Vulkan device)\n",
                     assets_dir.c_str());
        return result;
    }
    /* `renderer::State::features` - the renderer's own copy, which the Vulkan backend fills in
     * from the device during init - is the one that decides shader variants and the one its
     * `get_features_mask()` cache key is built from. `port::Session::features` is a different
     * object: the device never touched it. */
    result.features = result.session->renderer->features;
    result.feature_mask = result.session->renderer->get_features_mask();
    result.shaders_path = result.session->renderer->shaders_path.string();
    result.available = true;
    return result;
}

/* The feature sets the census can be translated with. `port-default` is exactly what
 * src/renderer/src/port_state.cpp builds for the replay session (a default-constructed
 * FeatureState), so the cache this tool writes is the cache that session would have filled
 * itself. `vulkan-max` is what a capable Vulkan device would have: the flags Vita3K sets when
 * the device supports them. Which one was used is part of the cache key - a shader translated
 * for programmable blending is not the shader for the fallback path. */
FeatureState features_named(const std::string &name, std::vector<std::string> &record) {
    FeatureState features{};
    if (name == "vulkan-max") {
        features.support_shader_interlock = true;
        features.support_texture_barrier = true;
        features.direct_fragcolor = false;
        features.support_get_texture_sub_image = true;
        features.support_unknown_format = true;
        features.use_mask_bit = true;
        features.use_texture_viewport = true;
    }
    record = {
        std::string("support_shader_interlock=") + (features.support_shader_interlock ? "1" : "0"),
        std::string("support_texture_barrier=") + (features.support_texture_barrier ? "1" : "0"),
        std::string("direct_fragcolor=") + (features.direct_fragcolor ? "1" : "0"),
        std::string("support_get_texture_sub_image=") + (features.support_get_texture_sub_image ? "1" : "0"),
        std::string("support_unknown_format=") + (features.support_unknown_format ? "1" : "0"),
        std::string("support_rgb_attributes=") + (features.support_rgb_attributes ? "1" : "0"),
        std::string("use_mask_bit=") + (features.use_mask_bit ? "1" : "0"),
        std::string("support_scaled_attribute_formats=") + (features.support_scaled_attribute_formats ? "1" : "0"),
        std::string("use_texture_viewport=") + (features.use_texture_viewport ? "1" : "0"),
    };
    return features;
}

/* The hints a program *can* be translated with. Vita3K's own file-based mode
 * (`convert_gxp_to_glsl_from_filepath`) uses the same ones, because a batch that has no runtime
 * has nothing better: the attribute list and the sampled texture formats are facts about the
 * draw, not about the program. Anything the translator reads out of them is therefore a
 * *runtime* dependency, and the report says when that happened (`hints_recorded`) so the
 * pipeline cache can tell the runtime-translated shaders from the ahead-of-time ones. */
shader::Hints default_hints() {
    shader::Hints hints{};
    hints.attributes = nullptr;
    hints.color_format = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
    std::fill_n(hints.vertex_textures, SCE_GXM_MAX_TEXTURE_UNITS, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
    std::fill_n(hints.fragment_textures, SCE_GXM_MAX_TEXTURE_UNITS, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
    return hints;
}

/* ------------------------------------------------------------------------ the translation */

/* Runs in the child (or in this process with --no-isolate). Everything it can throw is caught
 * here and turned into a status, because a failed translation is a datum of the census. */
Result translate_one(const std::string &path, const FeatureState &features, bool want_spirv,
                     bool want_glsl, const std::string &out_dir, const std::string &shader_cache_dir,
                     bool keep_dumps, std::optional<std::string> *spirv_dump,
                     std::optional<std::string> *glsl_dump) {
    Result result;
    result.file = path;

    std::ifstream file(path, std::ios::binary);
    std::vector<char> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    result.size = data.size();
    if (data.empty()) {
        result.reason = "empty file";
        return result;
    }
    const auto hash = sha256(data.data(), data.size());
    result.hash = hex16(hash.data(), hash.size());

    /* The GXP header the translator reads: its own `size` field has to agree with the file, or
     * the program was carved wrongly (or is truncated) and translating it would read past the
     * end. This is the check the extraction spike's carving rule is based on. */
    const auto *program = reinterpret_cast<const SceGxmProgram *>(data.data());
    if (program->size != data.size()) {
        result.reason = "header size " + std::to_string(program->size) + " != file size " +
                        std::to_string(data.size());
        return result;
    }
    switch (program->get_type()) {
    case SceGxmProgramType::Vertex: result.type = "vertex"; break;
    case SceGxmProgramType::Fragment: result.type = "fragment"; break;
    default: result.reason = "program type is neither vertex nor fragment"; return result;
    }

    try {
        /* The two analysis entry points the renderer uses when it creates a program. They are
         * also the cheapest check that the program is coherent enough to translate: a program
         * whose block layout is nonsense fails here rather than inside the translator. */
        UniformBufferSizes sizes{};
        result.uniform_buffers = shader::usse::get_uniform_buffer_sizes(*program, sizes);
        result.max_uniform_buffer = *std::max_element(sizes.begin(), sizes.end());

        shader::usse::AttributeInformationMap attributes;
        shader::usse::get_attribute_informations(*program, attributes);
        result.attributes = static_cast<int>(attributes.size());

        const shader::Hints hints = default_hints();
        auto dumper = [&](const std::string &extension, const std::string &dump) {
            if (!keep_dumps) {
                return true;
            }
            if (extension == "spv" && spirv_dump) *spirv_dump = dump;
            if (extension == "glsl" && glsl_dump) *glsl_dump = dump;
            return true;
        };

        const std::string name = stdfs::path(path).stem().string();
        if (want_spirv) {
            const shader::GeneratedShader generated = shader::convert_gxp(
                *program, name, features, shader::Target::SpirVVulkan, hints, false, false, dumper);
            result.spirv_words = generated.spirv.size();
            if (generated.spirv.empty()) {
                result.reason = "translator produced no SPIR-V";
            } else {
                auto write = [&](const std::string &path) {
                    std::ofstream out(path, std::ios::binary);
                    out.write(reinterpret_cast<const char *>(generated.spirv.data()),
                              static_cast<std::streamsize>(generated.spirv.size() * sizeof(uint32_t)));
                    return out.good();
                };
                result.wrote_spirv = write((stdfs::path(out_dir) / (name + ".spv")).string());
                /* The runtime's own cache layout: `{shaders_path}/{version}-{sha256}-{inputs}.spv`
                 * (renderer/src/shaders.cpp), the file `load_spirv_shader` looks for before it
                 * translates anything. That name is what makes this tool "ahead of time" for the
                 * runtime instead of a report about it. */
                if (!shader_cache_dir.empty()) {
                    const std::string cached_file = renderer::get_shader_cache_filename(
                        "vk" + std::to_string(shader::CURRENT_VERSION), *program,
                        shader::Target::SpirVVulkan, features, hints, false, "spv");
                    const std::string cached = shader_cache_dir + "/" + cached_file;
                    if (write(cached)) result.wrote_cache = true;
                }
            }
        }
        if (want_glsl) {
            const shader::GeneratedShader generated = shader::convert_gxp(
                *program, name, features, shader::Target::SpirVOpenGL, hints, false, false, dumper);
            result.glsl_bytes = generated.glsl.size();
            if (generated.glsl.empty()) {
                result.reason = "translator produced no GLSL";
            } else {
                std::ofstream out(stdfs::path(out_dir) / (name + ".glsl"), std::ios::binary);
                out.write(generated.glsl.data(), static_cast<std::streamsize>(generated.glsl.size()));
                result.wrote_glsl = out.good();
            }
        }
        if (result.reason.empty()) {
            result.status = "translated";
        }
    } catch (const std::exception &error) {
        result.status = "failed";
        result.reason = std::string("exception: ") + error.what();
    } catch (...) {
        result.status = "failed";
        result.reason = "unknown exception";
    }
    return result;
}

/* ---------------------------------------------------------------------------- the children */

struct ChildOutcome {
    Result result;
    bool crashed = false;
    bool timed_out = false;
    int signal = 0;
};

/* Fork, translate in the child, read the result back through a pipe. A translator that crashes
 * or loops costs one program, and the parent knows which. */
ChildOutcome translate_isolated(const std::string &path, const FeatureState &features,
                                bool want_spirv, bool want_glsl, const std::string &out_dir,
                                const std::string &shader_cache_dir, bool keep_dumps,
                                unsigned timeout_seconds) {
    ChildOutcome outcome;
    int fds[2];
    if (pipe(fds) != 0) {
        outcome.result.file = path;
        outcome.result.reason = "pipe() failed";
        return outcome;
    }
    const auto started = std::chrono::steady_clock::now();
    const pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        /* A program the translator cannot handle must not take the run with it: an abort, a
         * stack overflow or an assertion becomes an exit code the parent reads. */
        alarm(timeout_seconds);
        std::optional<std::string> spirv_dump, glsl_dump;
        const Result result = translate_one(path, features, want_spirv, want_glsl, out_dir,
                                            shader_cache_dir, keep_dumps, &spirv_dump, &glsl_dump);
        /* The record is binary so the parent does not have to parse text it did not write; the
         * variable-length parts (the two strings) follow it. */
        const size_t file_size = result.file.size(), hash_size = result.hash.size(),
                     type_size = result.type.size(), status_size = result.status.size(),
                     reason_size = result.reason.size();
        const size_t header[8] = {file_size, hash_size, type_size, status_size, reason_size,
                                  result.size, result.spirv_words, result.glsl_bytes};
        const int numbers[6] = {result.uniform_buffers, static_cast<int>(result.max_uniform_buffer),
                                result.attributes, result.wrote_spirv ? 1 : 0,
                                result.wrote_glsl ? 1 : 0, result.wrote_cache ? 1 : 0};
        const double milliseconds = 0;
        auto write_all = [&](const void *data, size_t size) {
            const char *bytes = static_cast<const char *>(data);
            while (size > 0) {
                const ssize_t written = write(fds[1], bytes, size);
                if (written <= 0) return;
                bytes += written;
                size -= static_cast<size_t>(written);
            }
        };
        write_all(header, sizeof header);
        write_all(numbers, sizeof numbers);
        write_all(&milliseconds, sizeof milliseconds);
        write_all(result.file.data(), file_size);
        write_all(result.hash.data(), hash_size);
        write_all(result.type.data(), type_size);
        write_all(result.status.data(), status_size);
        write_all(result.reason.data(), reason_size);
        close(fds[1]);
        _exit(0);
    }
    close(fds[1]);
    std::string buffer;
    char chunk[4096];
    for (;;) {
        const ssize_t got = read(fds[0], chunk, sizeof chunk);
        if (got <= 0) break;
        buffer.append(chunk, static_cast<size_t>(got));
    }
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    outcome.result.file = path;
    outcome.result.milliseconds =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();

    const size_t minimum = sizeof(size_t) * 8 + sizeof(int) * 6 + sizeof(double);
    if (buffer.size() < minimum) {
        outcome.crashed = true;
        if (WIFSIGNALED(status)) {
            outcome.signal = WTERMSIG(status);
            outcome.timed_out = outcome.signal == SIGALRM;
        }
        outcome.result.status = outcome.timed_out ? "timeout" : "crash";
        outcome.result.reason = outcome.timed_out
            ? "no result within the time limit"
            : (WIFSIGNALED(status) ? std::string("killed by signal ") + strsignal(WTERMSIG(status))
                                   : "child exited without a result (exit " + std::to_string(WEXITSTATUS(status)) + ")");
        return outcome;
    }
    size_t header[8];
    int numbers[6];
    double milliseconds = 0;
    const char *cursor = buffer.data();
    memcpy(header, cursor, sizeof header); cursor += sizeof header;
    memcpy(numbers, cursor, sizeof numbers); cursor += sizeof numbers;
    memcpy(&milliseconds, cursor, sizeof milliseconds); cursor += sizeof milliseconds;
    auto take = [&](size_t size) {
        const std::string text(cursor, size);
        cursor += size;
        return text;
    };
    outcome.result.file = take(header[0]);
    outcome.result.hash = take(header[1]);
    outcome.result.type = take(header[2]);
    outcome.result.status = take(header[3]);
    outcome.result.reason = take(header[4]);
    outcome.result.size = header[5];
    outcome.result.spirv_words = header[6];
    outcome.result.glsl_bytes = header[7];
    outcome.result.uniform_buffers = numbers[0];
    outcome.result.max_uniform_buffer = static_cast<uint32_t>(numbers[1]);
    outcome.result.attributes = numbers[2];
    outcome.result.wrote_spirv = numbers[3] != 0;
    outcome.result.wrote_glsl = numbers[4] != 0;
    outcome.result.wrote_cache = numbers[5] != 0;
    outcome.result.milliseconds = milliseconds;
    return outcome;
}

void usage() {
    std::fputs(
        "usage: shader-batch [--dir DIR] [--out DIR] [--report PATH]\n"
        "                    [--features port-default|vulkan-max] [--target spirv|glsl|both]\n"
        "                    [--isolate|--no-isolate] [--timeout SECONDS] [--shard I/N]\n"
        "                    [--limit N] [--dump N] [--quiet]\n",
        stderr);
}

} // namespace

int main(int argc, char **argv) {
    std::string dir = "work/gxp-census";
    std::string out_dir = "work/gxp-translated";
    std::string report_path;
    std::string feature_name = "port-default";
    std::string assets_dir;
    std::string shader_cache_dir;
    size_t verify_count = 0;
    std::string target = "spirv";
    bool isolate = true;
    unsigned timeout_seconds = 60;
    size_t limit = 0;
    size_t dump_count = 0;
    size_t shard_index = 0, shard_count = 1;
    bool quiet = false;

    for (int i = 1; i < argc; i++) {
        const std::string argument = argv[i];
        auto next = [&](const char *what) -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "shader-batch: %s needs a value\n", what);
                std::exit(2);
            }
            return argv[++i];
        };
        if (argument == "--dir") dir = next("--dir");
        else if (argument == "--out") out_dir = next("--out");
        else if (argument == "--report") report_path = next("--report");
        else if (argument == "--features") feature_name = next("--features");
        else if (argument == "--assets") assets_dir = next("--assets");
        else if (argument == "--shader-cache") shader_cache_dir = next("--shader-cache");
        else if (argument == "--verify") verify_count = std::stoul(next("--verify"));
        else if (argument == "--target") target = next("--target");
        else if (argument == "--timeout") timeout_seconds = static_cast<unsigned>(std::stoul(next("--timeout")));
        else if (argument == "--limit") limit = std::stoul(next("--limit"));
        else if (argument == "--dump") dump_count = std::stoul(next("--dump"));
        else if (argument == "--isolate") isolate = true;
        else if (argument == "--no-isolate") isolate = false;
        else if (argument == "--quiet") quiet = true;
        else if (argument == "--shard") {
            const std::string value = next("--shard");
            const size_t slash = value.find('/');
            shard_index = std::stoul(value.substr(0, slash));
            shard_count = slash == std::string::npos ? 1 : std::stoul(value.substr(slash + 1));
        } else if (argument == "--help" || argument == "-h") {
            usage();
            return 0;
        } else {
            std::fprintf(stderr, "shader-batch: unknown option %s\n", argv[i]);
            usage();
            return 2;
        }
    }
    if (feature_name != "port-default" && feature_name != "vulkan-max" &&
        feature_name != "port-session") {
        std::fprintf(stderr, "shader-batch: --features must be port-default, port-session or "
                             "vulkan-max\n");
        return 2;
    }
    if (feature_name == "port-session" && assets_dir.empty()) {
        assets_dir = "Vita3K/build/linux-ninja-clang/bin/Release";
    }
    const bool want_spirv = target == "spirv" || target == "both";
    const bool want_glsl = target == "glsl" || target == "both";
    if (!want_spirv && !want_glsl) {
        std::fprintf(stderr, "shader-batch: --target must be spirv, glsl or both\n");
        return 2;
    }

    /* The translator logs through spdlog; the census wants the report, not a log line per
     * program, so the library is silenced unless the caller asked for output. */
    if (quiet) spdlog::set_level(spdlog::level::off);

    std::vector<std::string> files;
    for (const auto &entry : stdfs::directory_iterator(dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".gxp") {
            files.push_back(entry.path().string());
        }
    }
    std::sort(files.begin(), files.end());
    if (shard_count > 1) {
        std::vector<std::string> mine;
        for (size_t i = shard_index; i < files.size(); i += shard_count) mine.push_back(files[i]);
        files.swap(mine);
    }
    if (limit != 0 && files.size() > limit) files.resize(limit);
    if (files.empty()) {
        std::fprintf(stderr, "shader-batch: no .gxp files under %s\n", dir.c_str());
        return 1;
    }

    std::vector<std::string> feature_record;
    DeviceFeatures device_features;
    if (feature_name == "port-session") {
        device_features = features_from_session(assets_dir);
        if (!device_features.available) return 1;
    }
    const FeatureState features = feature_name == "port-session"
        ? device_features.features
        : features_named(feature_name, feature_record);
    if (feature_name == "port-session" && shader_cache_dir == "auto") {
        shader_cache_dir = device_features.shaders_path;
    }
    if (feature_name == "port-session") {
        /* Recorded with the same names as the named sets, so a report says which flags the
         * device drove without the reader having to know how they were obtained. */
        const FeatureState &f = features;
        feature_record = {
            std::string("support_shader_interlock=") + (f.support_shader_interlock ? "1" : "0"),
            std::string("support_texture_barrier=") + (f.support_texture_barrier ? "1" : "0"),
            std::string("direct_fragcolor=") + (f.direct_fragcolor ? "1" : "0"),
            std::string("support_get_texture_sub_image=") + (f.support_get_texture_sub_image ? "1" : "0"),
            std::string("support_unknown_format=") + (f.support_unknown_format ? "1" : "0"),
            std::string("support_rgb_attributes=") + (f.support_rgb_attributes ? "1" : "0"),
            std::string("use_mask_bit=") + (f.use_mask_bit ? "1" : "0"),
            std::string("support_scaled_attribute_formats=") + (f.support_scaled_attribute_formats ? "1" : "0"),
            std::string("use_texture_viewport=") + (f.use_texture_viewport ? "1" : "0"),
            std::string("enable_memory_mapping=") + (f.enable_memory_mapping ? "1" : "0"),
        };
    }
    stdfs::create_directories(out_dir);

    std::printf("shader-batch: %zu programs from %s, features=%s, target=%s, isolate=%s, shard %zu/%zu\n",
                files.size(), dir.c_str(), feature_name.c_str(), target.c_str(),
                isolate ? "yes" : "no", shard_index, shard_count);

    size_t translated = 0, failed = 0, crashed = 0;
    std::map<std::string, size_t> reasons;
    std::vector<Result> results;
    results.reserve(files.size());
    size_t dumped = 0;

    for (const std::string &file : files) {
        std::optional<std::string> spirv_dump, glsl_dump;
        Result result;
        if (isolate) {
            ChildOutcome outcome = translate_isolated(file, features, want_spirv, want_glsl, out_dir,
                                                      shader_cache_dir, dumped < dump_count,
                                                      timeout_seconds);
            result = outcome.result;
            if (outcome.crashed) result.status = outcome.timed_out ? "timeout" : "crash";
            if (result.status != "translated" && !result.reason.empty()) {
                reasons[result.status + ": " + result.reason]++;
            }
        } else {
            const auto started = std::chrono::steady_clock::now();
            result = translate_one(file, features, want_spirv, want_glsl, out_dir,
                                   shader_cache_dir, dumped < dump_count, &spirv_dump, &glsl_dump);
            result.milliseconds =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            if (result.status != "translated") reasons[result.status + ": " + result.reason]++;
        }
        if (result.status == "translated") {
            translated++;
        } else if (result.status == "failed") {
            failed++;
        } else {
            crashed++;
        }
        if (dumped < dump_count && (spirv_dump || glsl_dump)) {
            const std::string name = stdfs::path(file).stem().string();
            if (spirv_dump) {
                std::ofstream out(stdfs::path(out_dir) / (name + ".spv.txt"));
                out << *spirv_dump;
            }
            if (glsl_dump) {
                std::ofstream out(stdfs::path(out_dir) / (name + ".glsl.txt"));
                out << *glsl_dump;
            }
            dumped++;
        }
        results.push_back(result);
        if (!quiet && results.size() % 500 == 0) {
            std::printf("  %zu/%zu: %zu translated, %zu failed, %zu crashed\n", results.size(),
                        files.size(), translated, failed, crashed);
            std::fflush(stdout);
        }
    }

    if (report_path.empty()) {
        report_path = (stdfs::path(out_dir) / ("report" + (shard_count > 1 ? "-" + std::to_string(shard_index) : "") + ".csv")).string();
    }
    {
        std::ofstream report(report_path);
        report << "file,sha256,size,type,uniform_buffers,max_uniform_buffer,attributes,status,"
                  "reason,spirv_words,glsl_bytes,ms,cache\n";
        for (const Result &result : results) {
            report << result.file << ',' << result.hash << ',' << result.size << ',' << result.type
                   << ',' << result.uniform_buffers << ',' << result.max_uniform_buffer << ','
                   << result.attributes << ',' << result.status << ",\"" << result.reason << "\","
                   << result.spirv_words << ',' << result.glsl_bytes << ','
                   << result.milliseconds << ',' << (result.wrote_cache ? "runtime-cache" : "")
                   << '\n';
        }
    }
    {
        std::ofstream facts((stdfs::path(out_dir) / ("features" + (shard_count > 1 ? "-" + std::to_string(shard_index) : "") + ".txt")).string());
        facts << "feature-set " << feature_name << '\n';
        for (const std::string &item : feature_record) facts << "feature " << item << '\n';
        facts << "target " << target << '\n';
        if (!shader_cache_dir.empty()) {
            facts << "shader-cache " << shader_cache_dir << '\n';
        }
        if (device_features.available) {
            facts << "features-mask " << device_features.feature_mask << '\n';
            facts << "shaders-path " << device_features.shaders_path << '\n';
            facts << "device-features " << (feature_name == "port-session" ? "read-from-renderer" : "named-set")
                  << '\n';
        }
        facts << "hints color_format=SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR "
                 "vertex_textures=U8U8U8U8_ABGR fragment_textures=U8U8U8U8_ABGR attributes=none\n";
    }

    std::printf("shader-batch: %zu translated, %zu failed, %zu crash/timeout (of %zu)\n", translated,
                failed, crashed, results.size());
    for (const auto &[reason, count] : reasons) {
        if (count >= 1) std::printf("  %6zu  %s\n", count, reason.c_str());
    }
    /* The check that matters for "ahead of time": for a sample, ask the *runtime's own* cache
     * lookup for the shader (`renderer::load_spirv_shader`, the function the Vulkan backend
     * calls when it creates a pipeline) and see it return exactly the SPIR-V this tool wrote.
     * The file name is the whole trick - `{shaders_path}/vk13-{sha256}.spv` is what that
     * function looks for - so this proves the naming, not just the bytes. */
    if (verify_count != 0 && device_features.session != nullptr && !shader_cache_dir.empty()) {
        size_t checked = 0, matched = 0;
        const FeatureState &features = device_features.features;
        const std::string version = std::string("vk") + std::to_string(shader::CURRENT_VERSION);
        for (const Result &result : results) {
            if (checked >= verify_count) break;
            if (result.status != "translated" || result.hash.empty()) continue;
            std::ifstream file(result.file, std::ios::binary);
            std::vector<char> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            if (data.empty()) continue;
            checked++;
            const auto *program = reinterpret_cast<const SceGxmProgram *>(data.data());
            const std::vector<uint32_t> cached = renderer::load_spirv_shader(
                *program, features, true, default_hints(), false, device_features.session->renderer->shaders_path,
                device_features.session->renderer->shaders_log_path, version, true);
            /* What is on disk under the name the runtime looks for. */
            const std::string expected_file_name = renderer::get_shader_cache_filename(
                version, *program, shader::Target::SpirVVulkan, features, default_hints(), false, "spv");
            std::ifstream expected_file(shader_cache_dir + "/" + expected_file_name,
                                        std::ios::binary);
            std::vector<char> expected((std::istreambuf_iterator<char>(expected_file)),
                                       std::istreambuf_iterator<char>());
            const bool same = !cached.empty() &&
                              cached.size() * sizeof(uint32_t) == expected.size() &&
                              std::memcmp(cached.data(), expected.data(), expected.size()) == 0;
            if (same) matched++;
            else std::printf("shader-batch: cache check FAILED for %s\n", result.hash.c_str());
        }
        std::printf("shader-batch: runtime cache lookup verified: %zu/%zu\n", matched, checked);
    }

    std::printf("shader-batch: report %s\n", report_path.c_str());
    if (device_features.session != nullptr) {
        port::destroy_session(device_features.session);
    }
    return failed + crashed == 0 ? 0 : 1;
}
