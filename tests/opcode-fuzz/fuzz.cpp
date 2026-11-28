// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// Per-opcode differential fuzzer: guest.h's C helpers against dynarmic's x64 JIT.
//
// PLAN.md step 3 / CLAUDE_REVIEW.md section 3. Two IR opcodes were wrong in guest.h and
// every completeness check the project had was blind to both: `Sub32`'s third argument
// (the carry flag, not an amount) and `RotateRight32` with a shift of zero (which is not
// RRX). Both are semantic, both are one line, and both survived the frontend-coverage
// harness, because "the opcode was emitted" says nothing about whether the C helper
// computes what dynarmic's JIT computes. This harness asks the second question, for every
// opcode the game's IR uses.
//
// How it works
// ------------
// For each opcode the emitter has a rule for (see gen_rules.py, which reads
// src/recompiler/emit_c.py), the harness:
//
//   1. hand-builds a one-instruction IR block for that opcode with chosen arguments and
//      gives it to dynarmic's x64 backend (`A32EmitX64::Emit`), then runs the emitted host
//      code with `BlockOfCode::RunCode` and reads the JIT state;
//   2. evaluates the C half - the same expression emit_c.py would have emitted, generated
//      into generated_rules.h - against the same inputs in a GuestCtx;
//   3. compares. For a value rule, the value; for a statement rule, the architectural state
//      (r0-r14, CPSR, FPSCR, the extension registers the instruction can reach, and guest
//      memory).
//
// Because dynarmic's JIT is the reference, the comparison is on what the *guest* sees: the
// JIT's own intermediate representations never enter into it.
//
// What is deliberately not compared, and why
// ------------------------------------------
//   * NZCVFlags-typed values. dynarmic's packed flag word is a backend-private encoding
//     (x86 `lahf` layout, see the comment at the top of a32_jitstate.cpp) while guest.h
//     uses CPSR-positioned bits, so comparing the words would report a mismatch for every
//     flag opcode while the guest-visible result is identical. `SetCpsrNZ*` are instead
//     compared *composed* with a flag producer - parent opcode, pseudo-op, setter, which is
//     the only way they occur - and the comparison is on the resulting CPSR. Same for the
//     GetNZFromOp / GetNZCVFromOp pair and for the FPSCR flag pair.
//   * `Cond` arguments: not reachable from this game's IR, and each would need the condition
//     names threaded through both sides. Opcodes taking one are reported as
//     "unable to construct" rather than silently skipped.
//   * Extension-register classes are never mixed within a case: dynarmic lays S/D/Q out
//     architecturally (4k/8k/16k inside ExtReg) while guest.h keeps one 128-bit slot per
//     register number, and the two only agree inside a class.
//
// Usage: opcode-fuzz [--seed N] [--iterations N] [--opcode NAME] [--coverage]
//
// See docs/notes/opcode-fuzzing.md for the design, the coverage table and how to read the
// mismatch output.

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "generated_rules.h"
#include "guest.h"

/* guest.h's read-watch hooks (`W2048_WATCH_READ`) are defined in the runtime's memory.c, which
 * this harness does not link: it evaluates the emitted expressions directly instead of going
 * through the block table, and it never arms a watch. Without these the harness does not link at
 * all, which is how it went unbuilt after the watch was added - the rule that every guest.h
 * change runs the fuzzer needs the fuzzer to build. */
u32 w2048_watch_read = 0;
u32 w2048_watch_read_size = 4;
void w2048_watch_read_hit(GuestCtx*, u32, u32, const char*) {}

#include "dynarmic/backend/x64/a32_emit_x64.h"
#include "dynarmic/backend/x64/a32_jitstate.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/callback.h"
#include "dynarmic/backend/x64/jitstate_info.h"
#include "dynarmic/frontend/A32/a32_location_descriptor.h"
#include "dynarmic/frontend/A32/a32_types.h"
#include "dynarmic/interface/A32/config.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/ir/acc_type.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/terminal.h"

namespace {

using Dynarmic::A32::ExtReg;
using Dynarmic::A32::Reg;
using Dynarmic::Backend::X64::A32EmitX64;
using Dynarmic::Backend::X64::A32JitState;
using Dynarmic::Backend::X64::ArgCallback;
using Dynarmic::Backend::X64::BlockOfCode;
using Dynarmic::Backend::X64::JitStateInfo;
using Dynarmic::Backend::X64::RunCodeCallbacks;
using Dynarmic::IR::Block;
using Dynarmic::IR::Inst;
using Dynarmic::IR::Opcode;
using Dynarmic::IR::Type;
using Dynarmic::IR::Value;

// ---------------------------------------------------------------------------- limits

// The flat guest region the two sides share. The project maps 4 GB; the fuzzer only needs
// enough for the addresses it generates, and 64 KB keeps a case's memory snapshot cheap.
constexpr u32 kMemorySize = 1u << 16;

// Where memory opcodes are pointed. Unaligned half the time on purpose: dynarmic has
// separate aligned and unaligned paths and guest.h's helpers are memcpy-based.
constexpr u32 kHitAddress = 0x1234;
constexpr u32 kHitAddressUnaligned = 0x1235;

// Comparison masks: only the bits dynarmic models are compared. Everything else is a
// property of the JIT's internal state, not of the guest's CPU.
constexpr u32 kCpsrMask = CPSR_NZCV | CPSR_Q | (0xFu << CPSR_GE_SHIFT);
// NZCV, QC and the FPSCR mode bits. The cumulative *exception* bits (the low byte) are
// deliberately not compared: guest.h has no FP exception model at all, so they would report
// a difference for every FP op that dynarmic can raise one from - a separate job, recorded
// in docs/notes/opcode-fixes.md.
constexpr u32 kFpscrMask = 0xFFF70000u;
constexpr u32 kFpscrNzcvMask = 0xF0000000u;

// guest.h does not model the FPCR (see its FP notes: the title never writes the rounding
// bits), and dynarmic's FP emitters assert when the rounding mode is not the reset one. So
// the fuzzer leaves the FPSCR *mode* bits at their reset values and randomises only the
// flags it compares - which is exactly the part guest.h claims to implement.
constexpr u32 kFpscrSeedMask = 0xF800009Fu;

// Extension register classes: inside dynarmic's ExtReg the byte offset of register k is
// 4k / 8k / 16k. guest.h keeps one 128-bit slot per register number, so its view of D_k is
// the low half of slot k and of S_k the low word.
enum class ExtClass { Single = 4, Double = 8, Quad = 16 };

// ------------------------------------------------------------------------------- rng

struct Rng {
    u64 state;
    explicit Rng(u64 seed) : state(seed ? seed : 0x9E3779B97F4A7C15ull) {}
    u64 next() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    }
    u32 next32() { return static_cast<u32>(next() >> 32); }
};

// --------------------------------------------------------------------------- memory

struct Memory {
    std::vector<u8> bytes = std::vector<u8>(kMemorySize, 0);

    void reset() { std::fill(bytes.begin(), bytes.end(), 0); }

    void write(u32 address, u64 value, unsigned width) {
        if (address + width > bytes.size()) return;
        for (unsigned i = 0; i < width; i++) bytes[address + i] = static_cast<u8>(value >> (8 * i));
    }

    u64 read(u32 address, unsigned width) const {
        if (address + width > bytes.size()) return 0;
        u64 value = 0;
        for (unsigned i = 0; i < width; i++) {
            value |= static_cast<u64>(bytes[address + i]) << (8 * i);
        }
        return value;
    }
};

// The JIT's window onto the guest. guest.h reads the same buffer through GuestCtx::mem, so
// a test's memory starts and ends identical on both sides.
struct Callbacks final : public Dynarmic::A32::UserCallbacks {
    Memory* memory = nullptr;
    u32 exclusive_tag = 0;  // address + 1 of the live exclusive access, as guest.h has it

    void Reset() { exclusive_tag = 0; }

    std::optional<std::uint32_t> MemoryReadCode(Dynarmic::A32::VAddr) override {
        return std::nullopt;
    }
    bool PreCodeReadHook(bool, Dynarmic::A32::VAddr, Dynarmic::A32::IREmitter&) override {
        return false;
    }
    void PreCodeTranslationHook(bool, Dynarmic::A32::VAddr, Dynarmic::A32::IREmitter&) override {}

    std::uint8_t MemoryRead8(Dynarmic::A32::VAddr vaddr) override {
        return static_cast<std::uint8_t>(memory->read(vaddr, 1));
    }
    std::uint16_t MemoryRead16(Dynarmic::A32::VAddr vaddr) override {
        return static_cast<std::uint16_t>(memory->read(vaddr, 2));
    }
    std::uint32_t MemoryRead32(Dynarmic::A32::VAddr vaddr) override {
        return static_cast<std::uint32_t>(memory->read(vaddr, 4));
    }
    std::uint64_t MemoryRead64(Dynarmic::A32::VAddr vaddr) override {
        return memory->read(vaddr, 8);
    }

    void MemoryWrite8(Dynarmic::A32::VAddr vaddr, std::uint8_t value) override {
        memory->write(vaddr, value, 1);
    }
    void MemoryWrite16(Dynarmic::A32::VAddr vaddr, std::uint16_t value) override {
        memory->write(vaddr, value, 2);
    }
    void MemoryWrite32(Dynarmic::A32::VAddr vaddr, std::uint32_t value) override {
        memory->write(vaddr, value, 4);
    }
    void MemoryWrite64(Dynarmic::A32::VAddr vaddr, std::uint64_t value) override {
        memory->write(vaddr, value, 8);
    }

    // The exclusives: dynarmic asks "is this the value you read exclusively?", so the
    // callback mirrors guest.h's tag model - only a preceding exclusive read of the same
    // address makes a write succeed.
    bool MemoryWriteExclusive8(Dynarmic::A32::VAddr vaddr, std::uint8_t value,
                               std::uint8_t expected) override {
        return ExclusiveWrite(vaddr, value, expected, 1);
    }
    bool MemoryWriteExclusive16(Dynarmic::A32::VAddr vaddr, std::uint16_t value,
                                std::uint16_t expected) override {
        return ExclusiveWrite(vaddr, value, expected, 2);
    }
    bool MemoryWriteExclusive32(Dynarmic::A32::VAddr vaddr, std::uint32_t value,
                                std::uint32_t expected) override {
        return ExclusiveWrite(vaddr, value, expected, 4);
    }
    bool MemoryWriteExclusive64(Dynarmic::A32::VAddr vaddr, std::uint64_t value,
                                std::uint64_t expected) override {
        return ExclusiveWrite(vaddr, value, expected, 8);
    }

    void InterpreterFallback(Dynarmic::A32::VAddr, size_t) override {}
    void CallSVC(std::uint32_t) override {}
    void ExceptionRaised(Dynarmic::A32::VAddr, Dynarmic::A32::Exception) override {}
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1000; }

private:
    bool ExclusiveWrite(u32 vaddr, u64 value, u64 expected, unsigned width) {
        const bool matched = exclusive_tag == vaddr + 1 && memory->read(vaddr, width) == expected;
        if (matched) memory->write(vaddr, value, width);
        exclusive_tag = 0;
        return matched;
    }
};

// Where the dispatcher goes when a block returns: `RunCode` only comes back to the host
// through the "force return" path, and the fuzzer has no next block.
const void* g_force_return = nullptr;
const void* LookupForceReturn(void*) { return g_force_return; }

// --------------------------------------------------------------------------- fixture

struct Fixture {
    Memory memory;
    Callbacks callbacks;
    Dynarmic::ExclusiveMonitor monitor{1};
    Dynarmic::A32::UserConfig conf;
    A32JitState state;
    std::optional<BlockOfCode> code;
    std::optional<A32EmitX64> emitter;
    u32 pc = 0x1000;

    Fixture() {
        callbacks.memory = &memory;
        conf.callbacks = &callbacks;
        // dynarmic's exclusive memory emitters assert on a monitor; one processor is enough,
        // and it gives the same "only a marked address can be written" rule guest.h's tag
        // model has.
        conf.global_monitor = &monitor;
        conf.processor_id = 0;
        conf.enable_cycle_counting = false;
        code.emplace(RunCodeCallbacks{std::make_unique<ArgCallback>(LookupForceReturn, 0),
                                      std::make_unique<ArgCallback>(+[](Callbacks*) {}, 0),
                                      std::make_unique<ArgCallback>(
                                          +[](Callbacks*) -> u64 { return 1000; }, 0),
                                      false},
                     JitStateInfo{state}, 64u * 1024 * 1024, [](BlockOfCode&) {});
        g_force_return = code->GetForceReturnFromRunCodeAddress();
        emitter.emplace(*code, conf, nullptr);
    }

    // Every case gets its own block location: the backend caches emitted blocks by location
    // descriptor, so reusing one would need explicit invalidation between cases.
    Block MakeBlock() {
        pc += 0x10;
        return Block{Dynarmic::IR::LocationDescriptor{
            Dynarmic::A32::LocationDescriptor{pc, Dynarmic::A32::PSR{0x10},
                                              Dynarmic::A32::FPSCR{0}}}};
    }
};

// IR::Block::AppendNewInst wants an initializer_list, so the variadic path goes through a
// switch on the arity.
void AppendInst(Block& block, Opcode opcode, const std::vector<Value>& args) {
    switch (args.size()) {
    case 0: block.AppendNewInst(opcode, {}); break;
    case 1: block.AppendNewInst(opcode, {args[0]}); break;
    case 2: block.AppendNewInst(opcode, {args[0], args[1]}); break;
    case 3: block.AppendNewInst(opcode, {args[0], args[1], args[2]}); break;
    case 4: block.AppendNewInst(opcode, {args[0], args[1], args[2], args[3]}); break;
    default:
        std::fprintf(stderr, "opcode-fuzz: %zu arguments is more than the IR supports\n",
                     args.size());
        std::abort();
    }
}

Inst& AppendInstBack(Block& block, Opcode opcode, const std::vector<Value>& args) {
    AppendInst(block, opcode, args);
    return block.back();
}

// ---------------------------------------------------------------------- opcode table

struct OpcodeInfo {
    Opcode opcode;
    std::string name;
    std::vector<Type> arg_types;
    Type result_type;
};

const std::map<std::string, std::vector<OpcodeInfo>>& OpcodeTable() {
    static const std::map<std::string, std::vector<OpcodeInfo>> table = [] {
        std::map<std::string, std::vector<OpcodeInfo>> built;
        for (size_t i = 0; i < Dynarmic::IR::OpcodeCount; i++) {
            const auto opcode = static_cast<Opcode>(i);
            OpcodeInfo info{opcode, Dynarmic::IR::GetNameOf(opcode), {},
                            Dynarmic::IR::GetTypeOf(opcode)};
            for (size_t arg = 0; arg < Dynarmic::IR::GetNumArgsOf(opcode); arg++) {
                info.arg_types.push_back(Dynarmic::IR::GetArgTypeOf(opcode, arg));
            }
            built[info.name].push_back(std::move(info));
        }
        return built;
    }();
    return table;
}

// The A32 and A64 frontends share opcode names in places (ReadMemory32 is both
// A32ReadMemory32 and A64ReadMemory32) and GetNameOf does not distinguish them; their
// arities differ, so the rule's arity picks the right one.
const OpcodeInfo* FindOpcode(const std::string& name, size_t arity) {
    const auto& table = OpcodeTable();
    const auto iter = table.find(name);
    if (iter == table.end()) return nullptr;
    for (const OpcodeInfo& info : iter->second) {
        if (info.arg_types.size() == arity) return &info;
    }
    return nullptr;
}

// ------------------------------------------------------------------------ arg model

enum class ArgClass { Scalar, Vector, CoreReg, ExtReg, AccType, Unsupported };

struct ArgShape {
    Type type = Type::Void;
    ArgClass klass = ArgClass::Unsupported;
    ExtClass ext_class = ExtClass::Quad;
    u32 ext_index = 0;  // the register number inside its class
    int q_slot = 0;     // for Vector: the extension slot the operand is read from
};

ExtClass ExtClassOf(const std::string& name) {
    if (name == "GetVector" || name == "SetVector") return ExtClass::Quad;
    if (name == "GetExtendedRegister32" || name == "SetExtendedRegister32") {
        return ExtClass::Single;
    }
    return ExtClass::Double;  // GetExtendedRegister64 / SetExtendedRegister64
}

ArgClass ClassOf(Type type) {
    switch (type) {
    case Type::U1:
    case Type::U8:
    case Type::U16:
    case Type::U32:
    case Type::U64:
        return ArgClass::Scalar;
    case Type::U128:
        return ArgClass::Vector;
    case Type::A32Reg:
        return ArgClass::CoreReg;
    case Type::A32ExtReg:
        return ArgClass::ExtReg;
    case Type::AccType:
        return ArgClass::AccType;
    default:
        return ArgClass::Unsupported;  // Cond, NZCVFlags, Opaque, Table, A64*
    }
}

// SetGEFlags' backend asserts its argument is a computed value, not an immediate - the IR
// only ever carries a value there. The harness feeds it from a seeded core register, which is
// the same shape, and seeds that register with the value the case chose.
bool RequiresComputedArg(const std::string& name, size_t index) {
    return name == "SetGEFlags" && index == 0;
}

std::vector<ArgShape> ShapesOf(const OpcodeInfo& info) {
    std::vector<ArgShape> shapes;
    int next_vector_slot = 4;
    for (Type type : info.arg_types) {
        ArgShape shape;
        shape.type = type;
        shape.klass = ClassOf(type);
        if (shape.klass == ArgClass::ExtReg) {
            shape.ext_class = ExtClassOf(info.name);
            shape.ext_index = 1;
            shape.q_slot = 1;
        } else if (shape.klass == ArgClass::Vector) {
            shape.ext_class = ExtClass::Quad;
            shape.q_slot = next_vector_slot++;
        }
        shapes.push_back(shape);
    }
    return shapes;
}

std::vector<u128> Scalars(std::initializer_list<u64> values) {
    std::vector<u128> out;
    for (u64 value : values) out.push_back(static_cast<u128>(value));
    return out;
}

// IEEE bit patterns worth testing every FP opcode at: signed zero, infinities, quiet and
// signalling NaN, the smallest denormal and the smallest normal, the largest finite value.
std::vector<u128> FloatEdges(bool wide) {
    if (wide) {
        return Scalars({0x0000000000000000ull, 0x8000000000000000ull, 0x3FF0000000000000ull,
                        0xBFF0000000000000ull, 0x7FF0000000000000ull, 0xFFF0000000000000ull,
                        0x7FF8000000000000ull, 0x7FF0000000000001ull, 0x0000000000000001ull,
                        0x800FFFFFFFFFFFFFull, 0x0010000000000000ull, 0x7FEFFFFFFFFFFFFFull,
                        0x4000000000000000ull, 0x3FE0000000000000ull});
    }
    return Scalars({0x00000000u, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x7F800000u,
                    0xFF800000u, 0x7FC00000u, 0x7F800001u, 0x00000001u, 0x807FFFFFu,
                    0x00800000u, 0x7F7FFFFFu, 0x40000000u, 0x3F000000u});
}


// The values a type is worth testing at. U8 gets the shift amounts the two known bugs lived
// at, plus the byte boundaries; U32/U64 get the sign and carry boundaries.
std::vector<u128> EdgesOf(Type type, const ArgShape& shape) {
    switch (shape.klass) {
    case ArgClass::CoreReg:
        return Scalars({0, 13, 14});
    case ArgClass::ExtReg: {
        std::vector<u128> out;
        for (u32 index = 0; index < 16; index++) out.push_back(index);
        return out;
    }
    case ArgClass::AccType:
        return Scalars({0});
    case ArgClass::Vector:
        return {0, 1, ~static_cast<u128>(0), static_cast<u128>(1) << 127,
                static_cast<u128>(1) << 63,
                (static_cast<u128>(0x0123456789ABCDEFull) << 64) | 0xFEDCBA9876543210ull};
    case ArgClass::Unsupported:
        return {};
    default:
        break;
    }
    switch (type) {
    case Type::U1:
        return Scalars({0, 1});
    case Type::U8:
        return Scalars({0, 1, 2, 7, 8, 15, 16, 23, 24, 31, 32, 33, 63, 64, 127, 128, 255});
    case Type::U16:
        return Scalars({0, 1, 8, 15, 16, 255, 256, 0x7FFF, 0x8000, 0xFFFF});
    case Type::U32:
        return Scalars({0, 1, 2, 0x0000FFFF, 0x00010000, 0x12345678, 0x7FFFFFFF, 0x80000000,
                        0xFFFFFFFF});
    case Type::U64:
        return Scalars({0, 1, 0x7FFFFFFF, 0x80000000, 0x00000000FFFFFFFF, 0x123456789ABCDEF0,
                        0x7FFFFFFFFFFFFFFF, 0x8000000000000000, 0xFFFFFFFFFFFFFFFF});
    default:
        return Scalars({0, 1});
    }
}

u128 BaseValueOf(Type type, const ArgShape& shape, u32 index) {
    if (shape.klass == ArgClass::Vector) {
        return (static_cast<u128>(0x1111111111111111ull * (index + 1)) << 64) |
               (0x2222222222222222ull * (index + 1));
    }
    switch (type) {
    case Type::U8:
        return 0x12;
    case Type::U16:
        return 0x1234;
    case Type::U64:
        return 0x123456789ABCDEF0ull;
    default:
        return 0x12345678u;
    }
}

u128 RandomValueOf(Type type, const ArgShape& shape, Rng& rng) {
    switch (shape.klass) {
    case ArgClass::Vector:
        return (static_cast<u128>(rng.next()) << 64) | rng.next();
    case ArgClass::CoreReg:
        return rng.next32() % 15;
    case ArgClass::ExtReg:
        return rng.next32() % 16;
    case ArgClass::AccType:
        return 0;
    default:
        break;
    }
    switch (type) {
    case Type::U1:
        return rng.next32() & 1;
    case Type::U8:
        return rng.next32() & 0xFF;
    case Type::U16:
        return rng.next32() & 0xFFFF;
    case Type::U64:
        return rng.next();
    default:
        return rng.next32();
    }
}

// Memory opcodes take their address in argument 1 (argument 0 is dynarmic's access-type tag,
// which has no bearing on the answer). Keep it inside the shared region.
u128 AddressValue(u32 case_index) {
    return (case_index & 1) ? kHitAddressUnaligned : kHitAddress;
}

bool IsMemoryOpcode(const std::string& name) {
    return name.rfind("ReadMemory", 0) == 0 || name.rfind("WriteMemory", 0) == 0 ||
           name.rfind("ExclusiveReadMemory", 0) == 0 ||
           name.rfind("ExclusiveWriteMemory", 0) == 0;
}

bool WritesMemory(const std::string& name) {
    return name.rfind("WriteMemory", 0) == 0 || name.rfind("ExclusiveWriteMemory", 0) == 0;
}

// Flag queries whose value is a dynarmic-private packed word rather than the architectural
// flag bits guest.h models: compared composed (see the file header), never directly.
// GetFpscrNZCV is not one of them: it reads fpsr_nzcv, which dynarmic keeps in CPSR
// positions, exactly as guest.h does.
bool IsPackedFlagQuery(const std::string& name) {
    return name == "GetNZFromOp" || name == "GetNZCVFromOp";
}

bool IsFlagQuery(const std::string& name) {
    return name == "GetCarryFromOp" || name == "GetGEFromOp" || name == "GetLowerFromOp" ||
           name == "GetNZCVFromOp" || name == "GetNZFromOp" || name == "GetOverflowFromOp" ||
           name == "GetUpperFromOp";
}

// --------------------------------------------------------------------- state seeding

struct ExtSeed {
    ExtClass klass;
    u32 index;
    u128 value;
};

struct MachineState {
    u32 regs[16] = {};
    u32 cpsr = 0x10;
    u32 fpscr = 0;
    std::vector<ExtSeed> ext;
};

void SeedJit(Fixture& fixture, const MachineState& seed) {
    fixture.state = A32JitState{};
    for (int i = 0; i < 16; i++) fixture.state.Reg[i] = seed.regs[i];
    fixture.state.SetCpsr(seed.cpsr);
    fixture.state.SetFpscr(seed.fpscr);
    for (const ExtSeed& entry : seed.ext) {
        const size_t width = static_cast<size_t>(entry.klass);
        const size_t offset = width * entry.index;
        if (offset + width > sizeof fixture.state.ExtReg) continue;
        const u128 value = entry.value;
        std::memcpy(reinterpret_cast<u8*>(fixture.state.ExtReg.data()) + offset, &value, width);
    }
}

u32 RawExtIndex(ExtClass klass, u32 index) {
    switch (klass) {
    case ExtClass::Single: return index;
    case ExtClass::Double: return 32 + index;
    default: return 64 + index;
    }
}

void SeedCtx(Fixture& fixture, GuestCtx& ctx, const MachineState& seed) {
    ctx = GuestCtx{};
    ctx.mem = fixture.memory.bytes.data();
    for (int i = 0; i < 16; i++) ctx.r[i] = seed.regs[i];
    ctx.cpsr = seed.cpsr;
    ctx.fpscr = seed.fpscr;
    for (const ExtSeed& entry : seed.ext) {
        ir_set_vector(&ctx, RawExtIndex(entry.klass, entry.index), entry.value);
    }
}

// The value of extension register `index` inside its own class, as each side represents it:
// dynarmic puts register k at byte 4k/8k/16k of ExtReg, guest.h keeps it in the low bits of
// slot k. Reading through the class keeps the two views comparable.
u128 JitExtView(const A32JitState& state, ExtClass klass, u32 index) {
    const size_t width = static_cast<size_t>(klass);
    const size_t offset = width * index;
    if (offset + width > sizeof state.ExtReg) return 0;
    u128 value = 0;
    std::memcpy(&value, reinterpret_cast<const u8*>(state.ExtReg.data()) + offset, width);
    return value;
}

u128 CtxExtValue(const GuestCtx& ctx, ExtClass klass, u32 index) {
    return ir_get_vector(&ctx, RawExtIndex(klass, index));
}

/* The C rule takes the dynarmic extreg number (S0-S31, D0-D31, Q0-Q15), not the
 * class-relative number the cases and the JIT's ExtReg enum use. */
std::vector<u128> CRuleArgs(const std::vector<u128>& args, const std::vector<ArgShape>& shapes) {
    std::vector<u128> out = args;
    for (size_t i = 0; i < shapes.size(); i++) {
        if (shapes[i].klass == ArgClass::ExtReg) {
            out[i] = RawExtIndex(shapes[i].ext_class, static_cast<u32>(args[i]));
        }
    }
    return out;
}

// ------------------------------------------------------------------------ reporting

struct Coverage {
    std::string reason;  // empty when the opcode was tested
    size_t cases = 0;
    size_t mismatches = 0;
    bool tested = false;
};

struct Report {
    std::map<std::string, Coverage> coverage;
    std::vector<std::string> mismatches;
    size_t cases = 0;
    size_t max_mismatches_per_opcode = 4;
    std::map<std::string, size_t> shown;

    Coverage& For(const std::string& opcode) { return coverage[opcode]; }

    void Mismatch_(const std::string& opcode, const std::string& detail) {
        For(opcode).mismatches++;
        if (shown[opcode]++ < max_mismatches_per_opcode) {
            mismatches.push_back(opcode + ": " + detail);
        }
    }
};

std::string Hex(u128 value) {
    char buffer[80];
    if (value >> 64) {
        std::snprintf(buffer, sizeof buffer, "0x%016" PRIx64 "%016" PRIx64,
                      static_cast<u64>(value >> 64), static_cast<u64>(value));
    } else {
        std::snprintf(buffer, sizeof buffer, "0x%" PRIx64, static_cast<u64>(value));
    }
    return buffer;
}

std::string ArgsText(const std::vector<u128>& args) {
    std::string text;
    for (u128 arg : args) {
        if (!text.empty()) text += ", ";
        text += Hex(arg);
    }
    return text;
}

// ------------------------------------------------------------------- the case runner

// How a rule's result gets out of the JIT and into the comparison. The IR has no "store a
// value of any width" opcode, so the result is widened (losslessly) into the register that
// can hold it, and read back from there:
//
//   U1   - the Q bit, via OrQFlag, the one opcode taking a U1 with an architectural trace
//   U8   - ZeroExtendByteToWord into r0
//   U16  - ZeroExtendHalfToWord into r0
//   U32  - r0
//   U64  - D0
//   U128 - Q0
//
// The guest.h side needs no sink: the generated rule already narrows its value exactly the
// way the emitter's declared local would.
enum class Sink { Statement, QFlag, Byte, Half, Word, Dword, Vector, PackedFlags };

Sink SinkOf(const char* rule_result) {
    if (rule_result == nullptr) return Sink::Statement;
    const std::string type = rule_result;
    if (type == "U1") return Sink::QFlag;
    if (type == "U8") return Sink::Byte;
    if (type == "U16") return Sink::Half;
    if (type == "U32") return Sink::Word;
    if (type == "U64") return Sink::Dword;
    if (type == "U128") return Sink::Vector;
    return Sink::PackedFlags;  // NZCVFlags: a backend-private word, compared composed
}

// Which setter the emitter pairs each flag query with. guest.h's SetCpsr* all take an
// NZCVFlags word, so the query decides which one is meaningful.
const char* DefaultSetterFor(const std::string& pseudo) {
    if (pseudo == "GetCarryFromOp") return "SetCpsrNZC";
    if (pseudo == "GetNZFromOp") return "SetCpsrNZ";
    // `QADD`/`QSUB`: the signed overflow is not a CPSR field of its own, it is accumulated
    // into Q by `A32OrQFlag`, which is the only consumer the frontend emits.
    if (pseudo == "GetOverflowFromOp") return "OrQFlag";
    return "SetCpsrNZCV";
}

const OcRule* FindRule(const std::string& name) {
    for (size_t i = 0; i < kOcRuleCount; i++) {
        if (name == kOcRules[i].name) return &kOcRules[i];
    }
    return nullptr;
}

const FlagProducer* FindFlagProducer(const std::string& pseudo, const std::string& parent) {
    for (size_t i = 0; i < kFlagProducerCount; i++) {
        if (pseudo == kFlagProducers[i].pseudo && parent == kFlagProducers[i].parent) {
            return &kFlagProducers[i];
        }
    }
    return nullptr;
}

struct CaseRunner {
    Fixture& fixture;
    Report& report;
    MachineState case_seed;
    MachineState pending_seed;

    // The IR has no "store this value of any width into a register" opcode, so a value rule's
    // result is widened to the register the JIT can hold it in, and read back from there.
    // Every widening used is lossless, so what is compared is the opcode's own work.
    std::vector<Value> BuildArgs(Block& block, const std::vector<ArgShape>& shapes,
                                 const std::vector<u128>& args, MachineState& seed,
                                 const std::string& name) {
        std::vector<Value> values;
        for (size_t i = 0; i < args.size(); i++) {
            const bool computed = RequiresComputedArg(name, i);
            const ArgShape& shape = shapes[i];
            const u128 arg = args[i];
            switch (shape.klass) {
            case ArgClass::Scalar:
                if (computed && i < 4) {
                    // A value the backend insists on reading from a register.
                    AppendInst(block, Opcode::A32GetRegister,
                               {Value(static_cast<Reg>(static_cast<u32>(Reg::R0) +
                                                       static_cast<u32>(i)))});
                    values.emplace_back(&block.back());
                    break;
                }
                switch (shape.type) {
                case Type::U1:
                    values.emplace_back(static_cast<bool>(arg & 1));
                    break;
                case Type::U8:
                    values.emplace_back(static_cast<u8>(arg));
                    break;
                case Type::U16:
                    values.emplace_back(static_cast<u16>(arg));
                    break;
                case Type::U64:
                    values.emplace_back(static_cast<u64>(arg));
                    break;
                default:
                    values.emplace_back(static_cast<u32>(arg));
                    break;
                }
                break;
            case ArgClass::CoreReg:
                values.emplace_back(static_cast<Reg>(static_cast<u32>(arg)));
                break;
            case ArgClass::ExtReg: {
                const u32 number = static_cast<u32>(arg);
                u32 encoded = number;
                switch (shape.ext_class) {
                case ExtClass::Single: encoded = number; break;
                case ExtClass::Double: encoded = static_cast<u32>(ExtReg::D0) + number; break;
                default: encoded = static_cast<u32>(ExtReg::Q0) + number; break;
                }
                // The register the opcode touches is this argument's own number; the case is
                // what puts a value in it. The seed writes through guest.h's architectural
                // accessor with the raw extreg number, so s/d/q aliasing is real here.
                seed.ext.push_back({shape.ext_class, number, 0});
                values.emplace_back(static_cast<ExtReg>(encoded));
                break;
            }
            case ArgClass::Vector: {
                // A U128 operand cannot be an IR immediate, so it comes out of an extension
                // register the seed fills.
                seed.ext.push_back({ExtClass::Quad, static_cast<u32>(shape.q_slot), arg});
                AppendInst(block, Opcode::A32GetVector,
                           {Value(static_cast<ExtReg>(static_cast<u32>(ExtReg::Q0) +
                                                      shape.q_slot))});
                values.emplace_back(&block.back());
                break;
            }
            case ArgClass::AccType:
                values.emplace_back(static_cast<Dynarmic::IR::AccType>(0));
                break;
            default:
                values.emplace_back(static_cast<u32>(arg));
                break;
            }
        }
        return values;
    }

    void RunBlock(Block& block) {
        fixture.monitor.Clear();
        SeedJit(fixture, pending_seed);
        const auto descriptor = fixture.emitter->Emit(block);
        fixture.code->RunCode(&fixture.state, descriptor.entrypoint);
    }

    u128 ReadResult(Sink sink) {
        switch (sink) {
        case Sink::QFlag:
            return (fixture.state.Cpsr() >> 27) & 1;
        case Sink::Dword:
            return JitExtView(fixture.state, ExtClass::Double, 0);
        case Sink::Vector:
            return JitExtView(fixture.state, ExtClass::Quad, 0);
        default:
            return fixture.state.Reg[0];
        }
    }

    // One opcode rule, one case: build, run through the JIT, evaluate the C half, compare.
    void RunRule(const OcRule& rule, const OpcodeInfo& info, const std::vector<u128>& args,
                 bool write_memory) {
        const Sink sink = SinkOf(rule.result);
        const std::vector<ArgShape> shapes = ShapesOf(info);
        const std::string& name = rule.name;

        pending_seed = case_seed;
        Block block = fixture.MakeBlock();
        const std::vector<Value> values = BuildArgs(block, shapes, args, pending_seed, name);
        if (sink != Sink::Statement && sink != Sink::PackedFlags) {
            Inst& produced = AppendInstBack(block, info.opcode, values);
            switch (sink) {
            case Sink::QFlag:
                // OrQFlag is the one opcode taking a U1 that leaves an architectural trace
                // (the Q bit) the harness can read back.
                AppendInst(block, Opcode::A32OrQFlag, {Value(&produced)});
                break;
            case Sink::Byte:
                AppendInst(block, Opcode::ZeroExtendByteToWord, {Value(&produced)});
                AppendInst(block, Opcode::A32SetRegister, {Value(Reg::R0), Value(&block.back())});
                break;
            case Sink::Half:
                AppendInst(block, Opcode::ZeroExtendHalfToWord, {Value(&produced)});
                AppendInst(block, Opcode::A32SetRegister, {Value(Reg::R0), Value(&block.back())});
                break;
            case Sink::Word:
                AppendInst(block, Opcode::A32SetRegister, {Value(Reg::R0), Value(&produced)});
                break;
            case Sink::Dword:
                AppendInst(block, Opcode::A32SetExtendedRegister64,
                           {Value(static_cast<ExtReg>(static_cast<u32>(ExtReg::D0))),
                            Value(&produced)});
                break;
            default:
                AppendInst(block, Opcode::A32SetVector,
                           {Value(static_cast<ExtReg>(static_cast<u32>(ExtReg::Q0))),
                            Value(&produced)});
                break;
            }
        } else {
            AppendInst(block, info.opcode, values);
        }
        block.SetTerminal(Dynarmic::IR::Term::ReturnToDispatch{});

        fixture.memory.reset();
        fixture.callbacks.Reset();
        RunBlock(block);
        const std::vector<u8> jit_memory = fixture.memory.bytes;

        if (sink != Sink::Statement && sink != Sink::PackedFlags) {
            // The C half runs here rather than first, because the JIT run resets the seed and
            // the rule may read the extension registers the seed filled.
            GuestCtx ctx;
            SeedCtx(fixture, ctx, pending_seed);
            const std::vector<u128> c_args = CRuleArgs(args, shapes);
            const u128 c_result = rule.eval(&ctx, c_args.data());
            u128 c_value = c_result;
            if (sink == Sink::QFlag) {
                // Mirror the sink: OrQFlag of the rule's value, applied by the emitter's own
                // rule, then read the Q bit back on both sides.
                const OcRule* or_q = FindRule("OrQFlag");
                const std::vector<u128> sink_args = {c_result};
                if (or_q != nullptr) {
                    or_q->eval(&ctx, sink_args.data());
                } else {
                    ctx.cpsr |= (static_cast<u32>(c_result) & 1) << 27;
                }
                c_value = (ctx.cpsr >> 27) & 1;
            }
            const u128 jit_value = ReadResult(sink);
            if (jit_value != c_value) {
                report.Mismatch_(name, "value: args=[" + ArgsText(args) + "] jit=" +
                                           Hex(jit_value) + " c=" + Hex(c_value));
            }
            return;
        }

        // A statement rule is judged on the architectural state it leaves behind. Both sides
        // start from the same memory, so the C run is done with it reset.
        fixture.memory.reset();
        GuestCtx ctx;
        SeedCtx(fixture, ctx, pending_seed);
        const std::vector<u128> c_args = CRuleArgs(args, shapes);
        rule.eval(&ctx, c_args.data());
        CompareStatement(rule, ctx, shapes, args, write_memory, jit_memory);
    }

    void CompareStatement(const OcRule& rule, const GuestCtx& ctx,
                          const std::vector<ArgShape>& shapes, const std::vector<u128>& args,
                          bool write_memory, const std::vector<u8>& jit_memory) {
        const std::string& name = rule.name;
        for (int i = 0; i <= 14; i++) {
            if (fixture.state.Reg[i] != ctx.r[i]) {
                report.Mismatch_(name, "r" + std::to_string(i) + ": args=[" + ArgsText(args) +
                                           "] jit=" + Hex(fixture.state.Reg[i]) +
                                           " c=" + Hex(ctx.r[i]));
                return;
            }
        }
        if ((fixture.state.Cpsr() & kCpsrMask) != (ctx.cpsr & kCpsrMask)) {
            report.Mismatch_(name, "cpsr: args=[" + ArgsText(args) + "] jit=" +
                                       Hex(fixture.state.Cpsr() & kCpsrMask) +
                                       " c=" + Hex(ctx.cpsr & kCpsrMask));
            return;
        }
        // ExceptionRaised goes through a host call, and the JIT's MXCSR save/restore latches
        // the host's SSE exception flags into the guest FPSCR cumulative bits. That is
        // bookkeeping in the JIT, not something guest.h claims to implement, so the FPSCR is
        // not compared for it.
        if (rule.name != std::string("ExceptionRaised") &&
            (fixture.state.Fpscr() & kFpscrMask) != (ctx.fpscr & kFpscrMask)) {
            report.Mismatch_(name, "fpscr: args=[" + ArgsText(args) + "] jit=" +
                                       Hex(fixture.state.Fpscr() & kFpscrMask) +
                                       " c=" + Hex(ctx.fpscr & kFpscrMask));
            return;
        }
        for (size_t i = 0; i < shapes.size(); i++) {
            const ArgShape& shape = shapes[i];
            const bool vector = shape.klass == ArgClass::Vector;
            if (!vector && shape.klass != ArgClass::ExtReg) continue;
            const ExtClass klass = vector ? ExtClass::Quad : shape.ext_class;
            const u32 index = vector ? static_cast<u32>(shape.q_slot)
                                     : static_cast<u32>(args[i]);
            const u128 jit_value = JitExtView(fixture.state, klass, index);
            const u128 c_value = CtxExtValue(ctx, klass, index);
            if (jit_value != c_value) {
                report.Mismatch_(name, "ext" + std::to_string(index) + ": args=[" +
                                           ArgsText(args) + "] jit=" + Hex(jit_value) +
                                           " c=" + Hex(c_value));
                return;
            }
        }
        if (write_memory) {
            for (u32 address = 0; address < kMemorySize; address++) {
                if (jit_memory[address] != fixture.memory.bytes[address]) {
                    report.Mismatch_(name, "memory[" + Hex(address) + "]: args=[" +
                                               ArgsText(args) + "] jit=" +
                                               Hex(jit_memory[address]) + " c=" +
                                               Hex(fixture.memory.bytes[address]));
                    return;
                }
            }
        }
    }

    // --- flag recipes ---------------------------------------------------------------
    // The emitter's flag rules are functions of a *parent* opcode: `GetCarryFromOp` of
    // RotateRight32 is `ir_ror32_carry(a, b, c)`. On the JIT side that is a pseudo-op
    // attached to the parent instruction, and the value only becomes guest-visible through
    // the setter that consumes it, so parent, pseudo-op and setter are run as one block and
    // the CPSR is what gets compared.

    void RunFlagRecipe(const std::string& parent_name, const std::string& pseudo,
                       const std::vector<u128>& args, const char* setter_override = nullptr) {
        const OcRule* parent_rule = FindRule(parent_name);
        if (parent_rule == nullptr || parent_rule->result == nullptr) return;
        const OpcodeInfo* parent = FindOpcode(parent_name, parent_rule->args);
        if (parent == nullptr) return;
        const Opcode pseudo_op = pseudo == "GetCarryFromOp"     ? Opcode::GetCarryFromOp
                                 : pseudo == "GetNZFromOp"      ? Opcode::GetNZFromOp
                                 : pseudo == "GetOverflowFromOp" ? Opcode::GetOverflowFromOp
                                                                : Opcode::GetNZCVFromOp;
        const std::string setter_name =
            setter_override != nullptr ? setter_override : DefaultSetterFor(pseudo);
        const bool fpscr_side = setter_name == "SetFpscrNZCV";
        const OcRule* setter = FindRule(setter_name);
        if (setter == nullptr) return;
        const std::string key = parent_name + "." + pseudo + "->" + setter_name;
        Coverage& coverage = report.For(key);

        const std::vector<ArgShape> shapes = ShapesOf(*parent);
        const bool parent_is_64 = parent->result_type == Type::U64;
        const FlagProducer* producer = FindFlagProducer(pseudo, parent_name);
        const bool has_rule = pseudo != "GetCarryFromOp" || producer != nullptr;
        if (!has_rule) {
            coverage.reason = "emit_c.py has no rule for this flag query of this parent";
            return;
        }
        coverage.tested = true;

        // --- JIT side
        pending_seed = case_seed;
        Block block = fixture.MakeBlock();
        const std::vector<Value> parent_values = BuildArgs(block, shapes, args, pending_seed, parent_name);
        Inst& parent_inst = AppendInstBack(block, parent->opcode, parent_values);
        if (parent_is_64) {
            AppendInst(block, Opcode::A32SetExtendedRegister64,
                       {Value(static_cast<ExtReg>(static_cast<u32>(ExtReg::D0))),
                        Value(&parent_inst)});
        } else {
            AppendInst(block, Opcode::A32SetRegister, {Value(Reg::R0), Value(&parent_inst)});
        }
        Inst& flag_inst = AppendInstBack(block, pseudo_op, {Value(&parent_inst)});
        if (fpscr_side) {
            AppendInst(block, Opcode::A32SetFpscrNZCV, {Value(&flag_inst)});
        } else if (pseudo == "GetCarryFromOp") {
            Inst& nz_inst = AppendInstBack(block, Opcode::GetNZFromOp, {Value(&parent_inst)});
            AppendInst(block, Opcode::A32SetCpsrNZC, {Value(&nz_inst), Value(&flag_inst)});
        } else if (pseudo == "GetNZFromOp") {
            AppendInst(block, Opcode::A32SetCpsrNZ, {Value(&flag_inst)});
        } else if (pseudo == "GetOverflowFromOp") {
            AppendInst(block, Opcode::A32OrQFlag, {Value(&flag_inst)});
        } else {
            AppendInst(block, Opcode::A32SetCpsrNZCV, {Value(&flag_inst)});
        }
        block.SetTerminal(Dynarmic::IR::Term::ReturnToDispatch{});

        fixture.memory.reset();
        fixture.callbacks.Reset();
        RunBlock(block);
        const u128 jit_parent = parent_is_64 ? JitExtView(fixture.state, ExtClass::Double, 0)
                                             : static_cast<u128>(fixture.state.Reg[0]);
        const u32 jit_flags = fpscr_side ? (fixture.state.Fpscr() & kFpscrMask)
                                         : (fixture.state.Cpsr() & kCpsrMask);

        // --- C side
        GuestCtx ctx;
        SeedCtx(fixture, ctx, pending_seed);
        const u128 c_parent = parent_rule->eval(&ctx, args.data());
        const u128 c_flag = producer != nullptr ? producer->eval(&ctx, args.data())
                             : parent_is_64     ? nz_of64(static_cast<u64>(c_parent))
                                                : nz_of32(static_cast<u32>(c_parent));
        std::vector<u128> setter_args;
        if (pseudo == "GetCarryFromOp") {
            const u128 c_nz = parent_is_64 ? nz_of64(static_cast<u64>(c_parent))
                                           : nz_of32(static_cast<u32>(c_parent));
            setter_args = {c_nz, c_flag};
        } else {
            setter_args = {c_flag};
        }
        setter->eval(&ctx, setter_args.data());
        const u32 c_flags = fpscr_side ? (ctx.fpscr & kFpscrMask) : (ctx.cpsr & kCpsrMask);

        if (jit_parent != c_parent) {
            report.Mismatch_(key, "parent value: args=[" + ArgsText(args) + "] jit=" +
                                      Hex(jit_parent) + " c=" + Hex(c_parent));
            return;
        }
        if (jit_flags != c_flags) {
            report.Mismatch_(key, std::string(fpscr_side ? "fpscr" : "cpsr") + ": args=[" +
                                      ArgsText(args) + "] jit=" + Hex(jit_flags) +
                                      " c=" + Hex(c_flags));
        }
    }

    // `GetNZFromOp(a_literal)`: the emitter answers with the N and Z of the literal alone.
    void RunImmediateFlagCase(const std::string& pseudo, u128 argument) {
        const std::string key = "immediate." + pseudo;
        Coverage& coverage = report.For(key);
        coverage.tested = true;
        const Opcode pseudo_op = pseudo == "GetNZFromOp" ? Opcode::GetNZFromOp
                                                         : Opcode::GetNZCVFromOp;
        const char* setter_name = pseudo == "GetNZFromOp" ? "SetCpsrNZ" : "SetCpsrNZCV";
        const OcRule* setter = FindRule(setter_name);
        if (setter == nullptr) {
            coverage.reason = "no setter rule";
            return;
        }

        pending_seed = case_seed;
        Block block = fixture.MakeBlock();
        Inst& flag_inst = AppendInstBack(block, pseudo_op, {Value(static_cast<u32>(argument))});
        if (pseudo_op == Opcode::GetNZFromOp) {
            AppendInst(block, Opcode::A32SetCpsrNZ, {Value(&flag_inst)});
        } else {
            AppendInst(block, Opcode::A32SetCpsrNZCV, {Value(&flag_inst)});
        }
        block.SetTerminal(Dynarmic::IR::Term::ReturnToDispatch{});

        fixture.memory.reset();
        fixture.callbacks.Reset();
        RunBlock(block);
        const u32 jit_cpsr = fixture.state.Cpsr() & kCpsrMask;

        GuestCtx ctx;
        SeedCtx(fixture, ctx, case_seed);
        const std::vector<u128> setter_args = {nz_of32(static_cast<u32>(argument))};
        setter->eval(&ctx, setter_args.data());

        if (jit_cpsr != (ctx.cpsr & kCpsrMask)) {
            report.Mismatch_(key, "cpsr: argument=" + Hex(argument) + " jit=" + Hex(jit_cpsr) +
                                      " c=" + Hex(ctx.cpsr & kCpsrMask));
        }
    }

    // An opcode whose *result* is an NZCVFlags word (FPCompare32, FPCompare64) cannot be
    // compared as a value - dynarmic's word is packed and guest.h's is CPSR-positioned - so
    // it is compared the way the game uses it: through the setter that consumes it.
    void RunPackedResultRecipe(const OcRule& rule, const OpcodeInfo& info,
                               const std::vector<u128>& args, const char* setter_name) {
        const std::string key = std::string(rule.name) + "->" + setter_name;
        Coverage& coverage = report.For(key);
        const OcRule* setter = FindRule(setter_name);
        if (setter == nullptr) {
            coverage.reason = "no setter rule";
            return;
        }
        coverage.tested = true;
        const bool fpscr_side = std::string(setter_name) == "SetFpscrNZCV";
        const std::vector<ArgShape> shapes = ShapesOf(info);

        pending_seed = case_seed;
        Block block = fixture.MakeBlock();
        const std::vector<Value> values = BuildArgs(block, shapes, args, pending_seed, rule.name);
        Inst& produced = AppendInstBack(block, info.opcode, values);
        AppendInst(block,
                   fpscr_side ? Opcode::A32SetFpscrNZCV : Opcode::A32SetCpsrNZCV,
                   {Value(&produced)});
        block.SetTerminal(Dynarmic::IR::Term::ReturnToDispatch{});

        fixture.memory.reset();
        fixture.callbacks.Reset();
        RunBlock(block);
        const u32 jit_flags = fpscr_side ? (fixture.state.Fpscr() & kFpscrMask)
                                         : (fixture.state.Cpsr() & kCpsrMask);

        GuestCtx ctx;
        SeedCtx(fixture, ctx, pending_seed);
        const std::vector<u128> c_args = CRuleArgs(args, shapes);
        const u128 c_word = rule.eval(&ctx, c_args.data());
        setter->eval(&ctx, std::vector<u128>{c_word}.data());
        const u32 c_flags = fpscr_side ? (ctx.fpscr & kFpscrMask) : (ctx.cpsr & kCpsrMask);

        if (jit_flags != c_flags) {
            report.Mismatch_(key, std::string(fpscr_side ? "fpscr" : "cpsr") + ": args=[" +
                                      ArgsText(args) + "] jit=" + Hex(jit_flags) +
                                      " c=" + Hex(c_flags));
        }
    }

    // The FPSCR flag read, composed the way the A32 frontend composes it: `vfp_VMRS` with
    // Rt == R15 does `SetCpsrNZCVRaw(GetFpscrNZCV())`. GetFpscrNZCV is directly comparable
    // as well (dynarmic keeps fpsr_nzcv in CPSR positions), so the value rule is covered in
    // the standalone pass; this is the pair the game actually runs.
    void RunFpscrRecipe(const MachineState& seed) {
        const std::string key = "GetFpscrNZCV->SetCpsrNZCVRaw";
        Coverage& coverage = report.For(key);
        const OcRule* get = FindRule("GetFpscrNZCV");
        const OcRule* set = FindRule("SetCpsrNZCVRaw");
        if (get == nullptr || set == nullptr) {
            coverage.reason = "no rule for one half of the pair";
            return;
        }
        coverage.tested = true;

        pending_seed = seed;
        Block block = fixture.MakeBlock();
        Inst& read_inst = AppendInstBack(block, Opcode::A32GetFpscrNZCV, {});
        AppendInst(block, Opcode::A32SetCpsrNZCVRaw, {Value(&read_inst)});
        block.SetTerminal(Dynarmic::IR::Term::ReturnToDispatch{});

        fixture.memory.reset();
        fixture.callbacks.Reset();
        RunBlock(block);
        const u32 jit_cpsr = fixture.state.Cpsr() & kCpsrMask;

        GuestCtx ctx;
        SeedCtx(fixture, ctx, seed);
        const u128 word = get->eval(&ctx, nullptr);
        set->eval(&ctx, std::vector<u128>{word}.data());

        if (jit_cpsr != (ctx.cpsr & kCpsrMask)) {
            report.Mismatch_(key, "cpsr: fpscr seed=" + Hex(seed.fpscr) + " jit=" +
                                      Hex(jit_cpsr) + " c=" + Hex(ctx.cpsr & kCpsrMask));
        }
    }
};

// ------------------------------------------------------------------- case generation

// Narrow a generated value to the range the type and the IR can hold. Both sides get the
// same value, so this is not a fudge: it is the precondition for the comparison being about
// the opcode rather than about an out-of-range immediate.
// Several FP conversions carry the rounding mode as an explicit IR argument, and what the harness
// does with it decides whether it can see a defect in it at all. Until 2026-10-26 every one of
// these arguments was pinned to 0, "because every block has the FPCR reset mode" - an assumption
// nobody had measured, and the one input that was wrong: measured over the whole IR dump,
//
//   * every float-to-int conversion is mode 3 (towards zero): 945 `vcvt.u32.f32`, 950
//     `vcvt.s32.f32`, 21 + 3 double forms and the 147 vector forms, because a C cast to an
//     integer compiles to `vcvtr`. guest.h rounded to nearest instead, so `(int)f` was wrong for
//     every f with a fraction of 0.5 or more and the differential was green throughout
//     (ANOM-042, GUARDRAILS 63);
//   * every int-to-float and float-to-double conversion is mode 0 (ties to even), which is what
//     a C cast does, so guest.h's cast is the right model there.
//
// The float-to-int ones are now *swept* over the five modes dynarmic's x64 backend implements
// (0..4), not pinned: guest.h's `ir_round_to_mode` claims all five, and a sweep checks the claim
// where a pin would only re-check the one the game uses. Mode 5 (`ToOdd`) is left out because the
// backend refuses the case outright (`map::at` out of its rounding-mode list), i.e. it is not a
// mode a converted value can have - which is also why guest.h models it as the truncation.
//
// Measured over the whole IR dump, not assumed: `grep -o '<op> ... U8#<n>' build/ir-eboot.txt`.
u32 RoundingModeArgIndex(const std::string& name) {
    if (name == "FPDoubleToSingle" || name == "FPSingleToDouble") return 1;
    if (name == "FPFixedU32ToSingle" || name == "FPFixedS32ToSingle" ||
        name == "FPFixedU32ToDouble" || name == "FPFixedS32ToDouble" ||
        name == "FPSingleToFixedU32" || name == "FPSingleToFixedS32" ||
        name == "FPDoubleToFixedU32" || name == "FPDoubleToFixedS32" ||
        name == "FPVectorToSignedFixed32" || name == "FPVectorToUnsignedFixed32" ||
        name == "FPVectorFromSignedFixed32" || name == "FPVectorFromUnsignedFixed32") {
        return 2;
    }
    return ~0u;
}

// What a rounding-mode argument becomes. The float-to-int conversions sweep the five modes both
// sides implement; the int-to-float and float-to-double ones are exact arithmetic whose mode the
// image pins at 0, so they keep it.
u32 RoundingModeConstrainedValue(const std::string& name, u32 value) {
    if (name == "FPSingleToFixedU32" || name == "FPSingleToFixedS32" ||
        name == "FPDoubleToFixedU32" || name == "FPDoubleToFixedS32" ||
        name == "FPVectorToSignedFixed32" || name == "FPVectorToUnsignedFixed32") {
        return value % 5;
    }
    return 0;
}

// The lane and position immediates the vector element/broadcast/extract opcodes take. The
// backend asserts when they are out of range (and guest.h's `lane & 3` masks them), so an
// out-of-range one is an input the IR never carries: the fuzzer holds these inside the range
// rather than reporting an impossible difference. VectorExtract's position is in *bits* and
// must be a multiple of 8, which is what the frontend's VEXT produces.
struct ArgConstraint {
    const char* name;
    size_t index;
    u32 limit;
    u32 step;
};

const ArgConstraint kArgConstraints[] = {
    // The fixed-point conversions' fraction-bit count: VCVT encodes `32 - fbits` in imm5,
    // so 0..32 are the values a guest can name and the only ones dynarmic's scaling factor
    // is defined for.
    {"FPFixedU32ToSingle", 1, 33, 1},  {"FPFixedS32ToSingle", 1, 33, 1},
    {"FPFixedU32ToDouble", 1, 33, 1},  {"FPFixedS32ToDouble", 1, 33, 1},
    {"FPSingleToFixedU32", 1, 33, 1},  {"FPSingleToFixedS32", 1, 33, 1},
    {"FPDoubleToFixedU32", 1, 33, 1},  {"FPDoubleToFixedS32", 1, 33, 1},
    {"FPVectorToSignedFixed32", 1, 33, 1},
    {"FPVectorToUnsignedFixed32", 1, 33, 1},
    {"FPVectorFromSignedFixed32", 1, 33, 1},
    {"FPVectorFromUnsignedFixed32", 1, 33, 1},
    {"VectorGetElement8", 1, 16, 1},   {"VectorGetElement16", 1, 8, 1},
    {"VectorGetElement32", 1, 4, 1},   {"VectorSetElement32", 1, 4, 1},
    {"VectorBroadcastElement8", 1, 16, 1},
    {"VectorBroadcastElement16", 1, 8, 1},
    {"VectorBroadcastElement32", 1, 4, 1},
    {"VectorBroadcastElement64", 1, 2, 1},
    {"VectorBroadcastElementLower32", 1, 4, 1},
    {"VectorExtract", 2, 128, 8},      {"VectorExtractLower", 2, 128, 8},
};

u128 ConstrainArg(const std::string& name, size_t index, size_t count, Type type, u128 value) {
    // The trailing U1 of an FP opcode is dynarmic's `fpcr_controlled` flag, and the emitter
    // drops it: guest.h models the environment the game's IR actually selects (0 - the ASIMD
    // standard value), so the fuzzer holds the flag there. Every FP op in this game's IR
    // passes 0 (measured over the whole dump).
    if (name.rfind("FP", 0) == 0 && index + 1 == count && type == Type::U1) return 0;
    for (const ArgConstraint& constraint : kArgConstraints) {
        if (name != constraint.name || index != constraint.index) continue;
        const u32 narrowed = static_cast<u32>(value % constraint.limit);
        return narrowed - (narrowed % constraint.step);
    }
    if (index == RoundingModeArgIndex(name)) return RoundingModeConstrainedValue(name, value);
    return value;
}

u128 NormalizeValue(Type type, const ArgShape& shape, u128 value) {
    switch (shape.klass) {
    case ArgClass::CoreReg:
        return value % 15;
    case ArgClass::ExtReg:
        return value % 16;
    case ArgClass::AccType:
        return 0;
    case ArgClass::Vector:
        return value;
    default:
        break;
    }
    switch (type) {
    case Type::U1:
        return value & 1;
    case Type::U8:
        return value & 0xFF;
    case Type::U16:
        return value & 0xFFFF;
    case Type::U32:
        return value & 0xFFFFFFFFull;
    default:
        return value;
    }
}

// Every opcode gets the same shape of test list: a baseline, all zeros, all ones, the sweep
// of edge values (each argument taking each edge in turn with the others at their base), and
// then random cases. The sweep is what makes "shift by 0", "shift by 32" and "carry in"
// certain rather than merely likely.
std::vector<std::vector<u128>> CasesFor(const std::string& name,
                                        const std::vector<ArgShape>& shapes, size_t iterations,
                                        Rng& rng) {
    std::vector<std::vector<u128>> cases;
    const size_t count = shapes.size();
    std::vector<u128> base(count);
    for (size_t i = 0; i < count; i++) base[i] = BaseValueOf(shapes[i].type, shapes[i], i);

    cases.push_back(base);
    cases.push_back(std::vector<u128>(count, 0));
    cases.push_back(std::vector<u128>(count, 1));

    const bool floating = name.rfind("FP", 0) == 0;
    const bool wide = name.find("64") != std::string::npos;
    for (size_t i = 0; i < count; i++) {
        std::vector<u128> edges = EdgesOf(shapes[i].type, shapes[i]);
        if (floating && shapes[i].klass == ArgClass::Scalar && shapes[i].type != Type::U1) {
            const std::vector<u128> fp = FloatEdges(wide || shapes[i].type == Type::U64);
            edges.insert(edges.end(), fp.begin(), fp.end());
        }
        for (u128 edge : edges) {
            std::vector<u128> args = base;
            args[i] = edge;
            cases.push_back(args);
        }
    }

    if (floating) {
        // A cartesian sweep over the values that make the special cases meet: the
        // one-argument-at-a-time sweep above can never reach inf + -inf, 0 * inf, or a NaN
        // next to a denormal.
        const std::vector<u128> special = {
            0x00000000u, 0x80000000u, 0x7F800000u, 0xFF800000u,
            0x7FC00000u, 0x7F800001u, 0x00000001u, 0x00800000u, 0x3F800000u,
        };
        std::vector<size_t> float_args;
        for (size_t j = 0; j < count; j++) {
            const bool trailing_control = j + 1 == count && shapes[j].type == Type::U1;
            if (shapes[j].klass == ArgClass::Scalar && shapes[j].type != Type::U1 &&
                !trailing_control) {
                float_args.push_back(j);
            }
        }
        if (float_args.size() >= 1 && float_args.size() <= 2) {
            for (size_t a = 0; a < special.size(); a++) {
                for (size_t b = 0; b < (float_args.size() > 1 ? special.size() : 1); b++) {
                    std::vector<u128> args = base;
                    args[float_args[0]] = special[a];
                    if (float_args.size() > 1) args[float_args[1]] = special[b];
                    cases.push_back(args);
                }
            }
        }
    }

    for (size_t i = 0; i < iterations; i++) {
        std::vector<u128> args(count);
        for (size_t j = 0; j < count; j++) {
            args[j] = RandomValueOf(shapes[j].type, shapes[j], rng);
        }
        cases.push_back(args);
    }

    for (std::vector<u128>& args : cases) {
        for (size_t j = 0; j < count; j++) {
            args[j] = ConstrainArg(name, j, shapes.size(), shapes[j].type,
                                   NormalizeValue(shapes[j].type, shapes[j], args[j]));
        }
    }
    return cases;
}

// Whether a coverage key names this opcode: keys are "Opcode", "Parent.Pseudo",
// "Opcode->Setter" or "Parent.Pseudo->Setter".
bool KeyMentions(const std::string& key, const std::string& name) {
    std::string token;
    for (size_t i = 0; i < key.size();) {
        if (key[i] == '.') {
            if (token == name) return true;
            token.clear();
            i++;
        } else if (key[i] == '-' && i + 1 < key.size() && key[i + 1] == '>') {
            if (token == name) return true;
            token.clear();
            i += 2;
        } else {
            token += key[i];
            i++;
        }
    }
    return token == name;
}

void SeedCaseState(CaseRunner& runner, Fixture& fixture, Rng& rng, u32 case_index) {
    runner.case_seed = MachineState{};
    for (int i = 0; i < 15; i++) {
        runner.case_seed.regs[i] = 0x1000u + 0x1111u * static_cast<u32>(i) + case_index;
    }
    runner.case_seed.cpsr = 0x10u | (rng.next32() & kCpsrMask);
    runner.case_seed.fpscr = rng.next32() & kFpscrSeedMask;
    // The memory opcodes only read something interesting if the buffer holds something.
    fixture.memory.reset();
    for (u32 offset = 0; offset < 256; offset++) {
        fixture.memory.bytes[kHitAddress + offset] = static_cast<u8>(0xA5 ^ offset);
    }
}

}  // namespace

int main(int argc, char** argv) {
    unsigned long long seed = 0xC0FFEE;
    size_t iterations = 32;
    std::string filter;

    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        if (arg == "--seed" && i + 1 < argc) {
            seed = std::strtoull(argv[++i], nullptr, 0);
        } else if (arg == "--iterations" && i + 1 < argc) {
            iterations = std::strtoul(argv[++i], nullptr, 0);
        } else if (arg == "--opcode" && i + 1 < argc) {
            filter = argv[++i];
        } else {
            std::fprintf(stderr,
                         "usage: %s [--seed N] [--iterations N] [--opcode NAME]\n", argv[0]);
            return 2;
        }
    }

    Fixture fixture;
    Report report;
    CaseRunner runner{fixture, report};
    Rng rng(seed);
    std::vector<std::string> packed_results;

    // Rules the emitter has but that cannot be rendered into C at all: they are reported
    // rather than silently missing from the coverage table.
    for (size_t i = 0; i < kUnrenderableRuleCount; i++) {
        Coverage& coverage = report.For(kUnrenderableRules[i].name);
        coverage.reason =
            std::string("emit_c.py rule not renderable: ") + kUnrenderableRules[i].reason;
    }

    // 1. Every opcode rule the emitter has, standalone.
    for (size_t r = 0; r < kOcRuleCount; r++) {
        const OcRule& rule = kOcRules[r];
        Coverage& coverage = report.For(rule.name);
        if (!filter.empty() && filter != rule.name) continue;
        if (rule.name == "OrQFlag") {
            coverage.reason = "used as the harness's U1 sink; exercised by every U1 rule";
            continue;
        }
        const OpcodeInfo* info = FindOpcode(rule.name, rule.args);
        if (info == nullptr) {
            coverage.reason = "emit_c.py has a rule, this dynarmic revision has no such opcode";
            continue;
        }
        if (IsFlagQuery(rule.name)) {
            coverage.reason = "flag query; covered composed (see the Parent.Pseudo->Setter rows)";
            continue;
        }
        if (rule.packed_flags) {
            coverage.reason = "takes an NZCVFlags argument; covered composed (see the Parent.Pseudo->Setter rows)";
            continue;
        }
        if (IsPackedFlagQuery(rule.name)) {
            coverage.reason = "packed flag word: compared composed";
            continue;
        }
        if (info->result_type == Type::NZCVFlags) {
            coverage.reason = "result is an NZCVFlags word: compared composed with a setter";
            packed_results.push_back(rule.name);
            continue;
        }
        const std::vector<ArgShape> shapes = ShapesOf(*info);
        bool unsupported = false;
        bool coprocessor = false;
        for (size_t i = 0; i < info->arg_types.size(); i++) {
            if (info->arg_types[i] == Type::CoprocInfo) coprocessor = true;
            if (shapes[i].klass == ArgClass::Unsupported) unsupported = true;
        }
        if (coprocessor) {
            coverage.reason =
                "dispatched to a Dynarmic::A32::Coprocessor, which the harness does not register";
            continue;
        }
        if (unsupported) {
            coverage.reason = "unsupported argument type (Cond / Opaque / A64 register)";
            continue;
        }
        coverage.tested = true;
        const bool memory = IsMemoryOpcode(rule.name);
        const auto cases = CasesFor(rule.name, shapes, iterations, rng);
        for (size_t c = 0; c < cases.size(); c++) {
            std::vector<u128> args = cases[c];
            if (memory) args[1] = AddressValue(static_cast<u32>(c));
            SeedCaseState(runner, fixture, rng, static_cast<u32>(c));
            for (size_t j = 0; j < args.size(); j++) {
                if (RequiresComputedArg(rule.name, j)) runner.case_seed.regs[j] = static_cast<u32>(args[j]);
            }
            // The backend asserts or throws on some IR it cannot encode (a U128 immediate, a
            // register class an opcode insists on). That is a "cannot construct" answer, not
            // a result, so it is recorded with the message rather than crashing the run.
            try {
                runner.RunRule(rule, *info, args, WritesMemory(rule.name));
            } catch (const std::exception& error) {
                coverage.tested = false;
                coverage.reason = std::string("the dynarmic backend refused a case: ") +
                                  error.what();
                break;
            }
            coverage.cases++;
            report.cases++;
        }
    }

    // 2. The flag rules, composed with a parent and the setter that consumes them. These are
    //    the opcodes the game uses that step 1 has to skip: the pseudo-ops themselves, the
    //    packed setters, and the parents whose flags the pseudo-ops ask about.
    if (filter.empty()) {
        // The pairs dynarmic's x64 backend actually defines. Beyond these it either has no
        // route to the flag at all (GetCarryFromOp is only handled by the emitters that call
        // GetAssociatedPseudoOperation for it, and its emitter asserts when the value was
        // never defined), which is recorded as "cannot construct" below rather than tested.
        struct FlagCase {
            const char* parent;
            const char* pseudo;
        };
        const FlagCase recipes[] = {
            // The comparisons and the logical ops the game uses GetNZFromOp for.
            {"Add32", "GetNZFromOp"},
            {"Sub32", "GetNZFromOp"},
            {"Add64", "GetNZFromOp"},
            {"Sub64", "GetNZFromOp"},
            {"And32", "GetNZFromOp"},
            {"AndNot32", "GetNZFromOp"},
            {"Eor32", "GetNZFromOp"},
            {"Or32", "GetNZFromOp"},
            {"Not32", "GetNZFromOp"},
            {"Mul32", "GetNZFromOp"},
            {"Mul64", "GetNZFromOp"},
            {"LogicalShiftLeft32", "GetNZFromOp"},
            {"LogicalShiftRight32", "GetNZFromOp"},
            {"ArithmeticShiftRight32", "GetNZFromOp"},
            // The only parents the emitter has an explicit GetNZCVFromOp rule for; the
            // generic path covers the rest, and is exercised through the immediate cases.
            {"Add32", "GetNZCVFromOp"},
            {"Sub32", "GetNZCVFromOp"},
            {"Add64", "GetNZCVFromOp"},
            {"Sub64", "GetNZCVFromOp"},
            // The overflow flag `QADD`/`QSUB` accumulate into the Q bit. dynarmic's x64 backend
            // has a route for the additions only (its `EmitAdd` asserts when asked about a
            // subtraction), so Add32 is the pair this harness can construct - and the one the
            // game uses (`FUN_8101a56e`).
            {"Add32", "GetOverflowFromOp"},
            // The carry producers the emitter has a rule for.
            {"LogicalShiftLeft32", "GetCarryFromOp"},
            {"LogicalShiftRight32", "GetCarryFromOp"},
            {"ArithmeticShiftRight32", "GetCarryFromOp"},
            {"RotateRight32", "GetCarryFromOp"},
            {"RotateRightExtended", "GetCarryFromOp"},
            {"MostSignificantWord", "GetCarryFromOp"},
            // dynarmic defines these; emit_c.py has no rule for them, which the coverage
            // table reports rather than hiding.
            {"Add32", "GetCarryFromOp"},
            {"Add64", "GetCarryFromOp"},
            {"Sub32", "GetCarryFromOp"},
            {"Sub64", "GetCarryFromOp"},
        };
        // Pairs where the emitter has a rule but the backend has no route to the flag: a
        // mismatch here would be untestable, so they are reported as such.
        const FlagCase backend_gaps[] = {
            {"LogicalShiftLeft64", "GetCarryFromOp"},
            {"LogicalShiftRight64", "GetCarryFromOp"},
        };
        for (const FlagCase& gap : backend_gaps) {
            Coverage& coverage =
                report.For(std::string(gap.parent) + "." + gap.pseudo);
            if (coverage.reason.empty()) {
                coverage.reason =
                    "dynarmic's x64 backend has no GetCarryFromOp route for this parent";
            }
        }
        for (const FlagCase& recipe : recipes) {
            const OcRule* parent_rule = FindRule(recipe.parent);
            if (parent_rule == nullptr) continue;
            const OpcodeInfo* parent = FindOpcode(recipe.parent, parent_rule->args);
            if (parent == nullptr) continue;
            const std::vector<ArgShape> shapes = ShapesOf(*parent);
            bool unsupported = false;
            for (const ArgShape& shape : shapes) {
                if (shape.klass == ArgClass::Unsupported) unsupported = true;
            }
            if (unsupported) continue;
            const auto cases = CasesFor(recipe.parent, shapes, iterations / 2 + 8, rng);
            for (size_t c = 0; c < cases.size(); c++) {
                SeedCaseState(runner, fixture, rng, static_cast<u32>(c));
                Coverage& coverage = report.For(std::string(recipe.parent) + "." +
                                                recipe.pseudo + "->" +
                                                DefaultSetterFor(recipe.pseudo));
                try {
                    runner.RunFlagRecipe(recipe.parent, recipe.pseudo, cases[c]);
                } catch (const std::exception& error) {
                    coverage.tested = false;
                    coverage.reason = std::string("the dynarmic backend refused a case: ") +
                                      error.what();
                    break;
                }
                if (coverage.tested) coverage.cases++;
                if (coverage.tested) report.cases++;
            }
        }

        // 3. The cases that need no parent instruction at all, plus the FPSCR flag path and
        //    the packed-setter variant.
        for (u128 argument : Scalars({0, 1, 0x80000000u, 0x7FFFFFFFu, 0xFFFFFFFFu})) {
            SeedCaseState(runner, fixture, rng, 0);
            runner.RunImmediateFlagCase("GetNZFromOp", argument);
            runner.RunImmediateFlagCase("GetNZCVFromOp", argument);
            report.For("immediate.GetNZFromOp").cases++;
            report.For("immediate.GetNZCVFromOp").cases++;
            report.cases += 2;
        }

        // SetFpscrNZCV takes the same packed word GetNZCVFromOp produces, so the pair is
        // compared the same way with the FPSCR as the observable.
        {
            const OpcodeInfo* add = FindOpcode("Add32", 3);
            if (add != nullptr) {
                const std::vector<ArgShape> shapes = ShapesOf(*add);
                const auto cases = CasesFor("Add32", shapes, iterations / 2 + 8, rng);
                for (size_t c = 0; c < cases.size(); c++) {
                    SeedCaseState(runner, fixture, rng, static_cast<u32>(c));
                    Coverage& coverage = report.For("Add32.GetNZCVFromOp->SetFpscrNZCV");
                    try {
                        runner.RunFlagRecipe("Add32", "GetNZCVFromOp", cases[c], "SetFpscrNZCV");
                    } catch (const std::exception& error) {
                        coverage.tested = false;
                        coverage.reason = std::string("the dynarmic backend refused a case: ") +
                                          error.what();
                        break;
                    }
                    coverage.cases++;
                    report.cases++;
                }
            }
        }

        // FPCompare32's flags reach the guest through SetFpscrNZCV (VMRS/VCMP) and through
        // SetCpsrNZCV (conditional execution); both are exercised.
        for (const std::string& name : packed_results) {
            const OcRule* rule_at = FindRule(name);
            if (rule_at == nullptr) continue;
            const OcRule& rule = *rule_at;
            const OpcodeInfo* info = FindOpcode(rule.name, rule.args);
            if (info == nullptr) continue;
            const std::vector<ArgShape> shapes = ShapesOf(*info);
            bool unsupported = false;
            for (const ArgShape& shape : shapes) {
                if (shape.klass == ArgClass::Unsupported) unsupported = true;
            }
            if (unsupported) {
                report.For(rule.name).reason = "unsupported argument type";
                continue;
            }
            for (const char* setter_name : {"SetFpscrNZCV", "SetCpsrNZCV", "SetCpsrNZCVRaw"}) {
                const auto cases = CasesFor(rule.name, shapes, iterations / 2 + 8, rng);
                for (size_t c = 0; c < cases.size(); c++) {
                    SeedCaseState(runner, fixture, rng, static_cast<u32>(c));
                    Coverage& composed = report.For(std::string(rule.name) + "->" + setter_name);
                    try {
                        runner.RunPackedResultRecipe(rule, *info, cases[c], setter_name);
                    } catch (const std::exception& error) {
                        composed.tested = false;
                        composed.reason = std::string("the dynarmic backend refused a case: ") +
                                          error.what();
                        break;
                    }
                    if (composed.tested) composed.cases++;
                    if (composed.tested) report.cases++;
                }
            }
        }

        for (u32 word : {0x00000010u, 0xF0000000u, 0x08000000u, 0xFFFFFFFFu, 0x40000000u}) {
            MachineState state;
            state.cpsr = 0x10;
            state.fpscr = word & kFpscrSeedMask;
            runner.RunFpscrRecipe(state);
            report.For("GetFpscrNZCV->SetCpsrNZCVRaw").cases++;
            report.cases++;
        }
    }

    // ---------------------------------------------------------------------------- report
    const bool anything_failed = !filter.empty() ? report.For(filter).mismatches > 0
                                                : !report.mismatches.empty();

    std::printf("=== mismatches (expected = dynarmic JIT, actual = guest.h) ===\n");
    if (report.mismatches.empty()) {
        std::printf("  none\n");
    } else {
        for (const std::string& line : report.mismatches) std::printf("  %s\n", line.c_str());
    }

    std::printf("\n=== coverage ===\n");
    size_t tested = 0, skipped = 0;
    for (const auto& [name, coverage] : report.coverage) {
        if (coverage.tested) {
            tested++;
            std::printf("  %-40s tested  %6zu cases  %s\n", name.c_str(), coverage.cases,
                        coverage.mismatches
                            ? ("MISMATCH x" + std::to_string(coverage.mismatches)).c_str()
                            : "green");
        } else {
            skipped++;
            std::printf("  %-32s skipped            %s\n", name.c_str(), coverage.reason.c_str());
        }
    }

    // The game's own opcode list is the coverage target: everything build/emit-report.txt
    // says the title's IR contains.
    size_t target_tested = 0;
    std::vector<std::string> target_missing;
    for (size_t i = 0; i < kGameOpcodeCount; i++) {
        const std::string name = kGameOpcodes[i];
        // A coverage key is "Opcode", "Parent.Pseudo", "Opcode->Setter" or
        // "Parent.Pseudo->Setter": the opcode is covered if its name is one of the pieces.
        bool covered = false;
        for (const auto& [key, coverage] : report.coverage) {
            if (coverage.tested && KeyMentions(key, name)) {
                covered = true;
                break;
            }
        }
        if (covered) {
            target_tested++;
        } else {
            target_missing.push_back(name);
        }
    }

    std::printf("\n=== summary ===\n");
    std::printf("  cases run          : %zu\n", report.cases);
    std::printf("  opcodes tested     : %zu (of %zu rules; %zu skipped)\n", tested, kOcRuleCount,
                skipped);
    std::printf("  mismatching opcodes: %zu\n",
                static_cast<size_t>(std::count_if(report.coverage.begin(), report.coverage.end(),
                                                  [](const auto& entry) {
                                                      return entry.second.mismatches > 0;
                                                  })));
    std::printf("  game opcodes (%zu) : %zu covered\n", kGameOpcodeCount, target_tested);
    if (!target_missing.empty()) {
        std::printf("  game opcodes not covered:\n");
        for (const std::string& name : target_missing) {
            std::printf("    %-30s %s\n", name.c_str(), report.For(name).reason.c_str());
        }
    }
    return anything_failed ? 1 : 0;
}
