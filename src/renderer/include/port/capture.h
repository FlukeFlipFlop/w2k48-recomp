// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* The capture format (PLAN step 7, serial step 2).
 *
 * A capture is what one frame of the guest needs for the renderer to draw it, with no game run
 * and no translated code: the guest memory the frame touches, and the sequence of renderer
 * commands the GXM layer produced from it.
 *
 * Why the *renderer* command stream and not GXM export calls: Vita3K's GXM module translates a
 * guest GXM call into one or more `renderer::Command`s (`renderer/commands.h`), and the renderer
 * consumes exactly those. Recording at that seam means the replay tool feeds the renderer the same
 * stream the emulator's renderer thread feeds it, without needing the GXM module, the kernel, or
 * any guest thread to run. (It is also the only seam that already exists: Vita3K's
 * SceGxmInternalForReplay.cpp is a 22-line guest-side stub with one UNIMPLEMENTED export, not a
 * recorder.)
 *
 * A `renderer::Command` is serialisable by construction:
 *
 *     struct Command {
 *         CommandOpcode opcode;          // 1 byte
 *         std::uint8_t flags = 0;        // 1 byte
 *         std::uint8_t data[0x20];       // 32 bytes of parameters
 *         int *status;                   // a host pointer: NOT serialised
 *         Command *next = nullptr;       // a host pointer: NOT serialised
 *     };
 *
 * The 32-byte payload holds guest *addresses* (Vita3K's `Ptr<T>`/`Address` are 32-bit guest
 * offsets into the flat region) and small POD values, so for most opcodes payload + the guest
 * memory it points at is the whole state of a command. The two Command host pointers are dropped
 * and rebuilt by the replay tool.
 *
 * Some payloads are not like that: they hold *host* pointers to objects the GXM layer built while
 * translating the guest call, and those objects are meaningless in another process (they are also
 * owned and freed by the renderer). Those commands are recorded *typed* (v2): the record carries a
 * kind saying which payload words are host pointers, plus an `aux` blob with the data behind them,
 * so the replay tool can construct objects of its own and rewrite the payload before submitting.
 * The replay tool owns the resources; the capture only describes them:
 *
 *     kind 0 Raw                payload is guest addresses and PODs; replay it verbatim
 *     kind 1 ContextSlot        op 0  CreateContext:       data[0] = unique_ptr<Context>*
 *     kind 2 RenderTargetSlot   op 1  CreateRenderTarget:  data[0] = unique_ptr<RenderTarget>*,
 *                                                          data[8] = SceGxmRenderTargetParams*
 *     kind 3 SetContext         op 10 SetContext:          data[0] = RenderTarget*,
 *                                                          data[8] = SceGxmColorSurface*,
 *                                                          data[16]= SceGxmDepthStencilSurface*
 *     kind 4 ScreenFilter       op 16 SetScreenFilter:     data[0] = std::string*
 *     kind 5 NewFrame           op 17 NewFrame:            data[0] = DisplayFrameInfo*,
 *                                                          data[8] = DisplayState*,
 *                                                          data[16]= Context*
 *     kind 6 VertexProgramState op 9  SetState(Program), is_fragment == false: the payload is the
 *                                                          guest program; aux carries the host-side
 *                                                          parts of it (see below)
 *     kind 7 FragmentProgramState op 9 SetState(Program), is_fragment == true: aux carries the
 *                                                          pipeline's colour blend attachment state
 *                                                          as the renderer built it from the patcher's
 *                                                          SceGxmBlendInfo (see below)
 *     kind 8 DrawStreams        op 4  Draw:                aux carries the draw-time vertex streams:
 *                                                          u32 count; count * { u32 address; u32 size; u8 bytes[size] }
 *     kind 9 UniformBlockBytes  op 9  SetState(UniformBuffer): aux carries the block's own bytes.
 *                                                          A uniform block is the one draw input the
 *                                                          guest rewrites between draws, and the
 *                                                          page snapshot keeps the first version of
 *                                                          each page: 907 of the 935 blocks one race
 *                                                          frame binds came out as zeros, which
 *                                                          replayed every vertex at the origin.
 *
 * Blocks are the same in all versions. File layout (little-endian, no padding):
 *
 *     char     magic[4]      "W204"
 *     uint32   version       1, 2 or 3
 *     uint32   frame         the guest frame the command stream starts at (a capture can begin at a
 *                            later frame: `W2048_CAPTURE_START`), so a replay can label what it
 *                            measures with the frame numbers the emulator uses
 *     uint32   block_count
 *     uint32   command_count
 *     blocks:    uint32 address; uint32 size; uint8 bytes[size]
 *     commands:  uint8 opcode; uint8 flags; uint8 data[32]              (version 1)
 *                uint8 opcode; uint8 flags; uint8 kind; uint8 reserved;
 *                uint8 data[32]; uint32 aux_size; uint8 aux[aux_size]   (version 2 and 3)
 *
 * The page set is only as complete as the ranges the writer asks for. A `SetState(Texture)` payload
 * carries a `SceGxmTexture` whose data address is *packed* (`data_addr << 2`), so the writer's
 * "any payload word above 0x60000000 is a pointer" scan cannot see it and textures have to be
 * requested explicitly (`gxm_capture_texture`); until that existed a race frame carried 86 of its
 * 105 world textures not at all, and a replay of it rendered them black. A texture's size comes from
 * the renderer's own mip-size function, not a second derivation of the format tables.
 */
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace port {

/* The payload size of a renderer command (renderer::MAX_COMMAND_DATA_SIZE). */
constexpr std::size_t COMMAND_DATA_SIZE = 0x20;

/* One block of guest memory: `address` is the guest address the bytes are loaded at. */
struct MemoryBlock {
    std::uint32_t address = 0;
    std::vector<std::uint8_t> bytes;
};

/* One renderer command, as it was recorded. `kind` is a TypedKind; version-1 captures read back
 * with every command Raw. `aux` holds whatever the kind needs to describe the objects its payload
 * points at, with these layouts (all sizes in bytes, `0xFFFFFFFF` as an id means "the object was
 * not created inside this capture"):
 *
 *     kind 1 ContextSlot       aux: empty
 *     kind 2 RenderTargetSlot  aux: u32 params_size; u8 params[params_size]
 *     kind 3 SetContext        aux: u32 render_target_id; u32 surface_flags; u32 color_size;
 *                                   u32 depth_size; u8 color[color_size]; u8 depth[depth_size]
 *                                   (surface_flags bit 0/1: the command held a color/depth
 *                                   pointer at all; the bytes are always present)
 *     kind 4 ScreenFilter      aux: u32 length; u8 text[length]
 *     kind 5 NewFrame          aux: u32 context_id; u32 frame_info_size;
 *                                   u8 frame_info[frame_info_size]  (size 0: no frame info)
 *     kind 6 VertexProgramState aux: u32 attribute_count; u32 stream_count; u32 attribute_size;
 *                                   u32 stream_size; u64 key_hash;
 *                                   u8 attributes[attribute_count * attribute_size];
 *                                   u8 streams[stream_count * stream_size]
 *     kind 7 FragmentProgramState aux: u32 state_present; u8 state[32]
 *                                   (the state bytes are a vk::PipelineColorBlendAttachmentState, i.e.
 *                                   the pipeline's blend enable/factors/op/write mask as the renderer
 *                                   built it. It is recorded rather than the 4-byte SceGxmBlendInfo
 *                                   because *absence* and *zeros* differ: `blend == nullptr` (the game
 *                                   created the program without blend info, which the mask-update
 *                                   program always does) leaves the renderer's default - blend
 *                                   disabled and all four colour channels written - while a zeroed
 *                                   SceGxmBlendInfo means colorMask 0, i.e. no colour channel written
 *                                   at all. A replay that conflates them draws nothing, in every
 *                                   frame, with no error anywhere.)
 *                                   (state_present == 0: the program object was not there to read)
 *                                   (SceGxmVertexProgram holds its attributes and streams as
 *                                   std::vector - host objects inside the guest allocation - so a
 *                                   capture has to carry their contents, exactly like the surfaces)
 *     kind 8 DrawStreams       aux: u32 count;
 *                                   count * { u32 address; u32 size; u8 bytes[size] }
 *     kind 9 UniformBlockBytes aux: u32 address; u32 size; u8 bytes[size]
 *                                   (written into guest memory before the command is submitted, so
 *                                   the block does not depend on a captured page at all)
 *
 * The ids number the create commands in the order they appear in the capture, which is also the
 * order the replay tool constructs its own objects in.
 */
enum class TypedKind : std::uint8_t {
    Raw = 0,
    ContextSlot = 1,
    RenderTargetSlot = 2,
    SetContext = 3,
    ScreenFilter = 4,
    NewFrame = 5,
    VertexProgramState = 6,
    FragmentProgramState = 7,
    DrawStreams = 8,
    UniformBlockBytes = 9,
};

constexpr std::uint32_t NO_OBJECT_ID = 0xFFFFFFFFu;

struct CommandRecord {
    std::uint8_t opcode = 0;
    std::uint8_t flags = 0;
    std::uint8_t kind = static_cast<std::uint8_t>(TypedKind::Raw);
    std::array<std::uint8_t, COMMAND_DATA_SIZE> data{};
    std::vector<std::uint8_t> aux;
};

/* Reads a little-endian u32/u64 out of a payload or aux blob (the payloads are whatever the
 * renderer pushed, and replay code cares about the values, not their alignment). */
std::uint32_t read_u32(const void *bytes);
std::uint64_t read_u64(const void *bytes);

/* Fills a payload word (the renderer treats the payload as unaligned bytes). */
void write_u32(void *bytes, std::uint32_t value);
void write_u64(void *bytes, std::uint64_t value);

/* Appends to an aux blob, for producers describing typed commands. */
void append_u32(std::vector<std::uint8_t> &aux, std::uint32_t value);
void append_bytes(std::vector<std::uint8_t> &aux, const void *data, std::size_t size);

struct Capture {
    std::uint32_t version = 3;
    std::uint32_t frame = 0;
    std::vector<MemoryBlock> blocks;
    std::vector<CommandRecord> commands;

    /* Total bytes of guest memory the capture carries. */
    std::size_t byte_count() const;
};

bool write_capture(const std::string &path, const Capture &capture);
bool load_capture(const std::string &path, Capture &out);

} // namespace port
