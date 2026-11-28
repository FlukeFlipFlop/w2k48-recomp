// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors
// Parts derived from Vita3K (https://github.com/Vita3K/Vita3K), GPL-2.0-or-later.

/* The capture format's reader and writer. See include/port/capture.h for the layout and for why
 * the renderer's command stream is the seam.
 *
 * The writer is deliberately dumb and dependency-free: the runtime (or the emulator, for a
 * reference capture) can produce a capture without linking any of the renderer port, which keeps
 * the producer side small enough to drop into the runtime's HLE layer as a patch.
 */

#include <port/capture.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace port {

namespace {

constexpr char MAGIC[4] = { 'W', '2', '0', '4' };
constexpr std::uint32_t VERSION_1 = 1;
constexpr std::uint32_t VERSION_2 = 2;
constexpr std::uint32_t VERSION_3 = 3;

bool write_bytes(std::FILE *file, const void *data, std::size_t size) {
    return std::fwrite(data, 1, size, file) == size;
}

bool read_bytes(std::FILE *file, void *out, std::size_t size) {
    return std::fread(out, 1, size, file) == size;
}

bool write_u32(std::FILE *file, std::uint32_t value) {
    return write_bytes(file, &value, sizeof value);
}

bool read_u32(std::FILE *file, std::uint32_t &value) {
    return read_bytes(file, &value, sizeof value);
}

} // namespace

std::uint32_t read_u32(const void *bytes) {
    std::uint32_t value = 0;
    std::memcpy(&value, bytes, sizeof value);
    return value;
}

std::uint64_t read_u64(const void *bytes) {
    std::uint64_t value = 0;
    std::memcpy(&value, bytes, sizeof value);
    return value;
}

void write_u32(void *bytes, std::uint32_t value) {
    std::memcpy(bytes, &value, sizeof value);
}

void write_u64(void *bytes, std::uint64_t value) {
    std::memcpy(bytes, &value, sizeof value);
}

void append_u32(std::vector<std::uint8_t> &aux, std::uint32_t value) {
    const auto *const bytes = reinterpret_cast<const std::uint8_t *>(&value);
    aux.insert(aux.end(), bytes, bytes + sizeof value);
}

void append_bytes(std::vector<std::uint8_t> &aux, const void *data, std::size_t size) {
    const auto *const bytes = static_cast<const std::uint8_t *>(data);
    aux.insert(aux.end(), bytes, bytes + size);
}

std::size_t Capture::byte_count() const {
    std::size_t total = 0;
    for (const MemoryBlock &block : blocks) {
        total += block.bytes.size();
    }
    return total;
}

bool write_capture(const std::string &path, const Capture &capture) {
    std::FILE *file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
        return false;
    }
    const std::uint32_t version = capture.version != 0 ? capture.version : VERSION_3;
    bool ok = write_bytes(file, MAGIC, sizeof MAGIC)
        && write_u32(file, version)
        && write_u32(file, capture.frame)
        && write_u32(file, static_cast<std::uint32_t>(capture.blocks.size()))
        && write_u32(file, static_cast<std::uint32_t>(capture.commands.size()));
    for (const MemoryBlock &block : capture.blocks) {
        ok = ok && write_u32(file, block.address)
            && write_u32(file, static_cast<std::uint32_t>(block.bytes.size()))
            && write_bytes(file, block.bytes.data(), block.bytes.size());
        if (!ok) {
            break;
        }
    }
    for (const CommandRecord &command : capture.commands) {
        const std::uint8_t reserved = 0;
        ok = ok && write_bytes(file, &command.opcode, sizeof command.opcode)
            && write_bytes(file, &command.flags, sizeof command.flags);
        if (version >= VERSION_2) {
            ok = ok && write_bytes(file, &command.kind, sizeof command.kind)
                && write_bytes(file, &reserved, sizeof reserved);
        }
        ok = ok && write_bytes(file, command.data.data(), command.data.size());
        if (version >= VERSION_2) {
            ok = ok && write_u32(file, static_cast<std::uint32_t>(command.aux.size()))
                && write_bytes(file, command.aux.data(), command.aux.size());
        }
        if (!ok) {
            break;
        }
    }
    std::fclose(file);
    return ok;
}

bool load_capture(const std::string &path, Capture &out) {
    std::FILE *file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return false;
    }
    char magic[4] = {};
    std::uint32_t version = 0;
    std::uint32_t block_count = 0;
    std::uint32_t command_count = 0;
    bool ok = read_bytes(file, magic, sizeof magic)
        && std::memcmp(magic, MAGIC, sizeof MAGIC) == 0
        && read_u32(file, version) && (version == VERSION_1 || version == VERSION_2 || version == VERSION_3)
        && read_u32(file, out.frame)
        && read_u32(file, block_count)
        && read_u32(file, command_count);
    out.version = version;
    out.blocks.clear();
    out.commands.clear();
    for (std::uint32_t index = 0; ok && index < block_count; index++) {
        MemoryBlock block;
        std::uint32_t size = 0;
        ok = read_u32(file, block.address) && read_u32(file, size);
        if (ok) {
            block.bytes.resize(size);
            ok = read_bytes(file, block.bytes.data(), size);
        }
        if (ok) {
            out.blocks.push_back(std::move(block));
        }
    }
    for (std::uint32_t index = 0; ok && index < command_count; index++) {
        CommandRecord command;
        ok = read_bytes(file, &command.opcode, sizeof command.opcode)
            && read_bytes(file, &command.flags, sizeof command.flags);
        if (ok && version >= VERSION_2) {
            std::uint8_t reserved = 0;
            ok = read_bytes(file, &command.kind, sizeof command.kind)
                && read_bytes(file, &reserved, sizeof reserved);
        }
        ok = ok && read_bytes(file, command.data.data(), command.data.size());
        if (ok && version >= VERSION_2) {
            std::uint32_t aux_size = 0;
            ok = read_u32(file, aux_size);
            if (ok && aux_size != 0) {
                command.aux.resize(aux_size);
                ok = read_bytes(file, command.aux.data(), aux_size);
            }
        }
        if (ok) {
            out.commands.push_back(std::move(command));
        }
    }
    std::fclose(file);
    return ok;
}

} // namespace port
