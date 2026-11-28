// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// A13: does dynarmic's A32 frontend, driven offline, decode every instruction this
// game uses?
//
// PLAN.md Phase 3 / Gemini plan D04 + A13. The recompiler is meant to be built on
// dynarmic's frontend (decoder + semantics) with our own C emitter. Before that
// commitment the plan asks for a harness that links *only* the frontend, walks the
// game's code, and counts the instructions that have no semantics at all. Target:
// zero. See docs/notes/recompiler-frontend.md for the verdict and the reasoning.
//
// Two walks, because "every byte a census calls code" and "every instruction the game
// can execute" are different questions:
//
//   * the linear walk steps through every byte of every census function. It is the
//     pessimistic upper bound, and it necessarily walks into literal pools, because
//     Ghidra's function bodies are a superset of the code;
//   * the reachable walk is a recursive descent from every function entry over the
//     block terminals, i.e. it only visits instructions control flow can arrive at.
//     It is the walk that answers A13.
//
// The verdict is the crossover between them: a gap the reachable walk also reports is
// a real hole in the frontend; a gap only the linear walk reports is data.
//
// How a failure shows up in this revision: the block translator tries DecodeVFP,
// DecodeASIMD, then DecodeArm, and on total failure calls TranslatorVisitor's
// arm_UDF()/thumb_UDF(), i.e. RaiseException(Exception::UndefinedInstruction), which
// emits an IR::Opcode::A32ExceptionRaised instruction and ends the block. That
// instruction carries the PC it was raised at and the exception, so failures are
// attributable to an address. Reading code through MemoryReadCode can also raise
// NoExecuteFault, which is expected at the end of readable memory and counted
// separately, as are the exceptions that are ordinary instructions (hint encodings,
// WFE/WFI, BKPT).
//
// Inputs: the decrypted ELF (loaded segments) and the census CSV
// (address,name,mode,size,...) from tools/analysis/ghidra/VitaCensus.java.
//
// Usage: frontend-coverage <elf> <functions.csv> [--limit N] [--verbose] [--dump ADDR]
//        [--linear] [--reachable]
#include <algorithm>
#include <csignal>
#include <csetjmp>
#include <unistd.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "dynarmic/frontend/A32/a32_ir_emitter.h"
#include "dynarmic/frontend/A32/a32_types.h"
#include "dynarmic/frontend/A32/a32_location_descriptor.h"
#include "dynarmic/frontend/A32/translate/a32_translate.h"
#include "dynarmic/frontend/A32/translate/translate_callbacks.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/terminal.h"
#include "dynarmic/ir/opt/passes.h"
#include "dynarmic/interface/A32/config.h"

namespace {

using Dynarmic::IR::Opcode;

struct Segment {
    std::uint32_t vaddr;
    std::uint32_t filesz;
    std::uint32_t flags;
    std::vector<std::uint8_t> data;
};

struct Image {
    std::vector<Segment> segments;

    bool load(const char* path) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            std::fprintf(stderr, "cannot open %s\n", path);
            return false;
        }
        std::vector<std::uint8_t> file((std::istreambuf_iterator<char>(in)),
                                       std::istreambuf_iterator<char>());
        if (file.size() < 52 || std::memcmp(file.data(), "\x7f"
                                                         "ELF",
                                            4) != 0) {
            std::fprintf(stderr, "%s: not an ELF\n", path);
            return false;
        }
        const auto rd16 = [&](std::size_t off) {
            return static_cast<std::uint16_t>(file[off] | (file[off + 1] << 8));
        };
        const auto rd32 = [&](std::size_t off) {
            return static_cast<std::uint32_t>(file[off]) |
                   (static_cast<std::uint32_t>(file[off + 1]) << 8) |
                   (static_cast<std::uint32_t>(file[off + 2]) << 16) |
                   (static_cast<std::uint32_t>(file[off + 3]) << 24);
        };
        const std::uint32_t phoff = rd32(28);
        const std::uint16_t phentsize = rd16(42);
        const std::uint16_t phnum = rd16(44);
        for (std::uint16_t i = 0; i < phnum; i++) {
            const std::size_t off = phoff + static_cast<std::size_t>(i) * phentsize;
            if (rd32(off) != 1) {   // PT_LOAD
                continue;
            }
            Segment seg{};
            const std::uint32_t p_offset = rd32(off + 4);
            seg.vaddr = rd32(off + 8);
            seg.filesz = rd32(off + 16);
            seg.flags = rd32(off + 24);
            if (p_offset + seg.filesz > file.size()) {
                continue;
            }
            seg.data.assign(file.begin() + p_offset, file.begin() + p_offset + seg.filesz);
            segments.push_back(std::move(seg));
        }
        return !segments.empty();
    }

    /* Only executable segments can hold code: the eboot's second segment is its data
     * (PF_X clear), and following control flow into it is how a walk fills up with
     * blocks that are really constants. */
    bool executable(std::uint32_t vaddr) const {
        for (const auto& segment : segments) {
            if (vaddr >= segment.vaddr && vaddr < segment.vaddr + segment.filesz) {
                return (segment.flags & 1u) != 0;      // PF_X
            }
        }
        return false;
    }

    std::optional<std::uint8_t> read_byte(std::uint32_t vaddr) const {
        for (const auto& seg : segments) {
            if (vaddr < seg.vaddr || vaddr - seg.vaddr + 1 > seg.filesz) {
                continue;
            }
            return seg.data[vaddr - seg.vaddr];
        }
        return std::nullopt;
    }

    std::optional<std::uint16_t> read_halfword(std::uint32_t vaddr) const {
        for (const auto& seg : segments) {
            if (vaddr < seg.vaddr || vaddr - seg.vaddr + 2 > seg.filesz) {
                continue;
            }
            const std::size_t off = vaddr - seg.vaddr;
            return static_cast<std::uint16_t>(seg.data[off]) |
                   (static_cast<std::uint16_t>(seg.data[off + 1]) << 8);
        }
        return std::nullopt;
    }

    std::optional<std::uint32_t> read_word(std::uint32_t vaddr) const {
        for (const auto& seg : segments) {
            if (vaddr < seg.vaddr || vaddr - seg.vaddr + 4 > seg.filesz) {
                continue;
            }
            const std::size_t off = vaddr - seg.vaddr;
            return static_cast<std::uint32_t>(seg.data[off]) |
                   (static_cast<std::uint32_t>(seg.data[off + 1]) << 8) |
                   (static_cast<std::uint32_t>(seg.data[off + 2]) << 16) |
                   (static_cast<std::uint32_t>(seg.data[off + 3]) << 24);
        }
        return std::nullopt;
    }
};

struct Function {
    std::uint32_t address;
    std::uint32_t size;
    bool thumb;
    std::string name;
};

class Callbacks final : public Dynarmic::A32::TranslateCallbacks {
public:
    explicit Callbacks(const Image& image) : image(image) {}

    std::optional<std::uint32_t> MemoryReadCode(Dynarmic::A32::VAddr vaddr) override {
        return image.read_word(vaddr);
    }
    bool PreCodeReadHook(bool, Dynarmic::A32::VAddr, Dynarmic::A32::IREmitter&) override {
        return true;
    }
    void PreCodeTranslationHook(bool, Dynarmic::A32::VAddr,
                                 Dynarmic::A32::IREmitter&) override {}
    std::uint64_t GetTicksForCode(bool, Dynarmic::A32::VAddr, std::uint32_t) override {
        return 1;
    }

private:
    const Image& image;
};

Function outside_function(std::uint32_t pc) {
    Function function{};
    function.address = pc;
    function.size = 0;
    function.thumb = false;
    function.name = "outside";
    return function;
}

/* Which census function owns an address. With discovery following control flow instead of
 * staying inside each function's range, a block can land outside every range - which is
 * itself the interesting result: it means the census's size for that function is short. */
class CensusIndex {
public:
    explicit CensusIndex(std::vector<Function> functions) : functions(std::move(functions)) {
        std::sort(this->functions.begin(), this->functions.end(),
                  [](const Function& a, const Function& b) { return a.address < b.address; });
        for (const auto& function : this->functions) {
            starts.push_back(function.address);
            ends.push_back(function.address + function.size);
        }
        std::sort(ends.begin(), ends.end());
    }

    /* Is this an address the census implies is code? Either a function claims it, or it
     * lands in the few bytes just past a function's end. The second case is real: the
     * crt0 in this game returns into the bytes immediately after the size Ghidra gave
     * FUN_81000000, and without it that epilogue is never lifted. It is also a useful
     * filter, because a data constant that happens to be written to LR is very unlikely
     * to land there. */
    bool plausible(std::uint32_t pc) const {
        if (owner(pc) != nullptr) {
            return true;
        }
        const auto found = std::upper_bound(ends.begin(), ends.end(), pc);
        if (found == ends.begin()) {
            return false;
        }
        const std::uint32_t end = *std::prev(found);
        return pc < end + 16;
    }

    const Function* owner(std::uint32_t pc) const {
        const auto found = std::upper_bound(starts.begin(), starts.end(), pc);
        if (found == starts.begin()) {
            return nullptr;
        }
        const Function& candidate = functions[static_cast<std::size_t>(found - starts.begin()) - 1];
        if (pc < candidate.address + candidate.size) {
            return &candidate;
        }
        return nullptr;
    }

private:
    std::vector<Function> functions;
    std::vector<std::uint32_t> starts;
    std::vector<std::uint32_t> ends;
};

// A 32-bit Thumb instruction has bits 15:11 of its first halfword in 11101..11111.
std::uint32_t thumb_instruction_size(std::uint32_t halfword) {
    return ((halfword >> 11) & 0x1F) >= 0x1D ? 4 : 2;
}

// The encoding that will be shown for a failing instruction. Thumb instructions are
// halfwords in the image, so showing a 32-bit aligned word would be misleading.
std::string encoding_of(const Image& image, std::uint32_t pc, bool thumb) {
    if (!thumb) {
        const auto word = image.read_word(pc).value_or(0);
        char buf[32];
        std::snprintf(buf, sizeof buf, "word 0x%08x", word);
        return buf;
    }
    const auto pair = image.read_word(pc & ~3u).value_or(0);
    const auto first = static_cast<std::uint16_t>((pc & 2) ? pair >> 16 : pair);
    char buf[48];
    if (thumb_instruction_size(first) == 2) {
        std::snprintf(buf, sizeof buf, "halfword 0x%04x", first);
    } else {
        const auto next = image.read_word((pc + 2) & ~3u).value_or(0);
        const auto second = static_cast<std::uint16_t>(((pc + 2) & 2) ? next >> 16 : next);
        std::snprintf(buf, sizeof buf, "halfwords 0x%04x 0x%04x", first, second);
    }
    return buf;
}

Dynarmic::A32::LocationDescriptor descriptor_for(std::uint32_t pc, bool thumb) {
    Dynarmic::A32::PSR psr;
    psr.T(thumb);
    psr.M(Dynarmic::A32::PSR::Mode::User);
    return Dynarmic::A32::LocationDescriptor{pc, psr, Dynarmic::A32::FPSCR{}};
}

// Not every ExceptionRaised is a decoding gap: hint instructions (YIELD/SEV/PLD),
// WFE/WFI and BKPT are raised on purpose. Only these three mean "the frontend has no
// semantics for this instruction".
enum class Kind { Failure, Expected, RangeEnd };

struct ExceptionInfo {
    const char* name;
    Kind kind;
};

ExceptionInfo exception_info(std::uint64_t code) {
    using Dynarmic::A32::Exception;
    switch (static_cast<Exception>(code)) {
    case Exception::UndefinedInstruction: return {"UndefinedInstruction", Kind::Failure};
    case Exception::UnpredictableInstruction: return {"UnpredictableInstruction", Kind::Failure};
    case Exception::DecodeError: return {"DecodeError", Kind::Failure};
    case Exception::SendEvent: return {"SendEvent", Kind::Expected};
    case Exception::SendEventLocal: return {"SendEventLocal", Kind::Expected};
    case Exception::WaitForInterrupt: return {"WaitForInterrupt", Kind::Expected};
    case Exception::WaitForEvent: return {"WaitForEvent", Kind::Expected};
    case Exception::Yield: return {"Yield", Kind::Expected};
    case Exception::Breakpoint: return {"Breakpoint", Kind::Expected};
    case Exception::PreloadData: return {"PreloadData", Kind::Expected};
    case Exception::PreloadDataWithIntentToWrite: return {"PreloadDataWithIntentToWrite", Kind::Expected};
    case Exception::PreloadInstruction: return {"PreloadInstruction", Kind::Expected};
    case Exception::NoExecuteFault: return {"NoExecuteFault", Kind::RangeEnd};
    }
    return {"unknown", Kind::Failure};
}

struct Stats {
    std::uint64_t instructions = 0;
    std::uint64_t blocks = 0;
    std::uint64_t failures = 0;           // undecodable / unpredictable / decode error
    std::uint64_t expected = 0;           // hint instructions, WFE/WFI, BKPT
    std::uint64_t range_ends = 0;         // read past readable memory
    std::map<std::string, std::uint64_t> by_exception;
    std::vector<std::string> examples;
    std::set<std::uint64_t> gap_sites;    // key(mode, pc) of every failure seen
    std::uint64_t layout_mismatches = 0;  // blocks whose size disagrees with our stepping

    /* Discovery: what control flow reaches, and where it came from. */
    std::uint64_t outside_census = 0;     // blocks no census function claims
    std::uint64_t extra_roots = 0;        // roots found by reading the IR, not the census
    std::uint64_t call_returns = 0;       // call continuations taken from PushRSB
    std::uint64_t table_roots = 0;        // Thumb function pointers read out of a table
    std::uint64_t table_branch_roots = 0; // Thumb TBB/TBH switch table branch targets
    std::uint64_t movw_movt_roots = 0;    // Thumb code pointers built by MOVW + MOVT
    std::uint64_t table_skipped = 0;      // table entries that are not Thumb function pointers
    std::uint64_t roots_rejected = 0;     // roots that point outside loaded memory
    std::uint64_t roots_undecodable = 0;  // roots a run asked for that do not decode
    std::uint64_t translate_faults = 0;   // blocks the frontend's asserts or a fault refused
    std::set<std::uint32_t> outside_addresses;
    std::vector<std::uint32_t> dropped_roots;
};

std::uint64_t gap_key(std::uint32_t pc, bool thumb) {
    return (static_cast<std::uint64_t>(thumb) << 32) | pc;
}

std::uint32_t key_pc(std::uint64_t key) {
    return static_cast<std::uint32_t>(key & 0xFFFFFFFF);
}

bool key_thumb(std::uint64_t key) {
    return (key >> 32) != 0;
}

/* Whether a block's own first instruction decoded. A root that came from a *run* is only
 * as good as that run's state: while imports are unimplemented the guest computes PCs out
 * of the answers it should not have got, so a root can land mid-instruction or in data.
 * Such a block says nothing about the frontend's coverage, so it is dropped instead of
 * being counted as a gap. */
bool block_decodes_own_pc(const Dynarmic::IR::Block& block, std::uint32_t pc) {
    for (const auto& instruction : block.Instructions()) {
        if (instruction.GetOpcode() != Opcode::A32ExceptionRaised) {
            continue;
        }
        if (instruction.GetArg(0).GetU32() == pc) {
            return exception_info(instruction.GetArg(1).GetU64()).kind != Kind::Failure;
        }
    }
    return true;
}

/* Translating a guess that is not code can *abort* instead of raising an exception:
 * dynarmic's frontend asserts are fatal (mcl calls std::terminate), and they were written
 * for a JIT whose only caller executes real code - a junk root holding `strdcs pc,[r0],-pc`
 * trips ASSERT(reg != A32::Reg::PC). Junk can also fault outright. One such address in a
 * list of several thousand roots must not cost a whole translation run, so translation runs
 * under a trap that turns a fatal signal into "this is not code" and the walk drops the
 * block. Outside a translation the handler re-raises, so a real fault still crashes loudly.
 */
sigjmp_buf translate_recovery;
volatile std::sig_atomic_t translating = 0;
/* The block being worked on, so a fatal signal outside a translation can say where it was.
 * There is no debugger on the machine this was written on, and "which address" is the first
 * question a fault raises. */
volatile std::sig_atomic_t fault_pc = 0;

void on_translate_fault(int signal_number, siginfo_t* info, void*) {
    if (translating) {
        siglongjmp(translate_recovery, 1);
    }
    char buffer[160];
    int length = std::snprintf(buffer, sizeof buffer,
                               "\nfatal signal %d (address %p) while processing 0x%08x\n",
                               signal_number, info != nullptr ? info->si_addr : nullptr,
                               (unsigned)fault_pc);
    if (length > 0) {
        const ssize_t ignored = write(2, buffer, (size_t)length);
        (void)ignored;
    }
    struct sigaction action = {};
    action.sa_handler = SIG_DFL;
    sigaction(signal_number, &action, nullptr);
    raise(signal_number);
}

/* Clears the trap on the way out of a protected region - and on the way out through a
 * `continue`. A longjmp does not run destructors, which is why the trip path clears it
 * itself. */
struct ClearTranslating {
    ~ClearTranslating() { translating = 0; }
};

const char* cond_name(Dynarmic::IR::Cond cond) {
    switch (cond) {
    case Dynarmic::IR::Cond::EQ: return "eq";
    case Dynarmic::IR::Cond::NE: return "ne";
    case Dynarmic::IR::Cond::CS: return "cs";
    case Dynarmic::IR::Cond::CC: return "cc";
    case Dynarmic::IR::Cond::MI: return "mi";
    case Dynarmic::IR::Cond::PL: return "pl";
    case Dynarmic::IR::Cond::VS: return "vs";
    case Dynarmic::IR::Cond::VC: return "vc";
    case Dynarmic::IR::Cond::HI: return "hi";
    case Dynarmic::IR::Cond::LS: return "ls";
    case Dynarmic::IR::Cond::GE: return "ge";
    case Dynarmic::IR::Cond::LT: return "lt";
    case Dynarmic::IR::Cond::GT: return "gt";
    case Dynarmic::IR::Cond::LE: return "le";
    case Dynarmic::IR::Cond::AL: return "al";
    case Dynarmic::IR::Cond::NV: return "nv";
    }
    return "?";
}

// A location descriptor is PC plus the CPSR bits that change what code at that PC
// means (Thumb, IT state, endianness) - i.e. the identity of a dynarmic block.
std::string location_text(const Dynarmic::A32::LocationDescriptor& descriptor) {
    char buf[96];
    const auto it = descriptor.IT().Value();
    if (it) {
        std::snprintf(buf, sizeof buf, "pc=%08x/%s+it%02x", descriptor.PC(),
                      descriptor.TFlag() ? "t" : "a", it);
    } else {
        std::snprintf(buf, sizeof buf, "pc=%08x/%s", descriptor.PC(),
                      descriptor.TFlag() ? "t" : "a");
    }
    return buf;
}

// The terminal as a small s-expression, so the emitter can read control flow (and the
// conditions on it) without knowing anything about boost::variant.
struct TerminalText : boost::static_visitor<std::string> {
    TerminalText() = default;      // boost's static_visitor constructor is protected
    std::string operator()(const Dynarmic::IR::Term::Invalid&) const { return "(invalid)"; }
    std::string operator()(const Dynarmic::IR::Term::Interpret& term) const {
        return "(interpret " + location_text(Dynarmic::A32::LocationDescriptor{term.next}) +
               " " + std::to_string(term.num_instructions) + ")";
    }
    std::string operator()(const Dynarmic::IR::Term::ReturnToDispatch&) const { return "(ret)"; }
    std::string operator()(const Dynarmic::IR::Term::LinkBlock& term) const {
        return "(link " + location_text(Dynarmic::A32::LocationDescriptor{term.next}) + ")";
    }
    std::string operator()(const Dynarmic::IR::Term::LinkBlockFast& term) const {
        return "(linkfast " + location_text(Dynarmic::A32::LocationDescriptor{term.next}) + ")";
    }
    std::string operator()(const Dynarmic::IR::Term::PopRSBHint&) const { return "(rsb)"; }
    std::string operator()(const Dynarmic::IR::Term::FastDispatchHint&) const { return "(fast)"; }
    std::string operator()(const Dynarmic::IR::Term::If& term) const {
        return "(if " + std::string(cond_name(term.if_)) + " " + visit(term.then_) + " " +
               visit(term.else_) + ")";
    }
    std::string operator()(const Dynarmic::IR::Term::CheckBit& term) const {
        return "(checkbit " + visit(term.then_) + " " + visit(term.else_) + ")";
    }
    std::string operator()(const Dynarmic::IR::Term::CheckHalt& term) const {
        return "(checkhalt " + visit(term.else_) + ")";
    }

    std::string visit(const Dynarmic::IR::Terminal& terminal) const {
        return boost::apply_visitor(*this, terminal);
    }
};

// One argument of one IR instruction. Instruction references carry the referenced
// instruction's index within the block; everything else is an immediate or an enum.
std::string argument_text(const Dynarmic::IR::Value& value,
                          const std::map<const Dynarmic::IR::Inst*, std::size_t>& indices) {
    char buf[160];
    if (value.IsEmpty()) {
        return "-";
    }
    if (!value.IsImmediate()) {
        if (value.GetInst() == nullptr) {
            return "!null";
        }
        const auto found = indices.find(value.GetInst());
        if (found == indices.end()) {
            /* An instruction that is not in this block. dynarmic's IR is block-local, so
             * this only turns up when decoding something that is not really code - and the
             * pointer cannot be dereferenced to ask what it was (it belongs to a block that
             * no longer exists). */
            return "!unlisted";
        }
        std::snprintf(buf, sizeof buf, "i%zu", found->second);
        return buf;
    }
    using Dynarmic::IR::Type;
    switch (value.GetType()) {
    case Type::U1:
    case Type::U8:
    case Type::U16:
    case Type::U32:
    case Type::U64:
        std::snprintf(buf, sizeof buf, "%s#%llx", Dynarmic::IR::GetNameOf(value.GetType()).c_str(),
                      static_cast<unsigned long long>(value.GetImmediateAsU64()));
        return buf;
    case Type::A32Reg:      // register references are immediates in the IR, but the
    case Type::A32ExtReg:   // immediate accessors only accept the integer types
        std::snprintf(buf, sizeof buf, "%s%d", value.GetType() == Type::A32Reg ? "reg" : "ext",
                      value.GetType() == Type::A32Reg
                          ? static_cast<int>(value.GetA32RegRef())
                          : static_cast<int>(value.GetA32ExtRegRef()));
        return buf;
    case Type::A64Reg:
        std::snprintf(buf, sizeof buf, "a64reg%d", static_cast<int>(value.GetA64RegRef()));
        return buf;
    case Type::A64Vec:
        std::snprintf(buf, sizeof buf, "a64vec%d", static_cast<int>(value.GetA64VecRef()));
        return buf;
    case Type::Cond:
        return std::string("cond") + cond_name(value.GetCond());
    case Type::AccType:
        std::snprintf(buf, sizeof buf, "acc%d", static_cast<int>(value.GetAccType()));
        return buf;
    case Type::NZCVFlags:
        // The only NZCVFlags immediate dynarmic produces is the empty marker.
        return "nzcv#empty";
    case Type::CoprocInfo: {
        const auto info = value.GetCoprocInfo();
        std::string text = "cop";
        for (const u8 byte : info) {
            std::snprintf(buf, sizeof buf, "%02x", byte);
            text += buf;
        }
        return text;
    }
    case Type::Table:
        return "table";
    default:
        break;
    }
    return "!" + Dynarmic::IR::GetNameOf(value.GetType());
}

void dump_ir_block(std::FILE* out, const Function& function,
                   const Dynarmic::A32::LocationDescriptor& descriptor,
                   const Dynarmic::IR::Block& block) {
    std::map<const Dynarmic::IR::Inst*, std::size_t> indices;
    std::size_t index = 0;
    for (const auto& instruction : block.Instructions()) {
        indices.emplace(&instruction, index++);
    }

    // The end location's *upper* bits matter: on a PC write dynarmic inherits the
    // FPSCR/IT bits of the block's end location and only takes T from the new PC.
    const auto end = Dynarmic::A32::LocationDescriptor{block.EndLocation()};
    std::fprintf(out, "block %s loc=%016llx end=%08x endloc=%016llx %s\n",
                 location_text(descriptor).c_str(),
                 static_cast<unsigned long long>(descriptor.UniqueHash()),
                 end.PC(), static_cast<unsigned long long>(end.UniqueHash()),
                 function.name.c_str());
    /* A block whose first instruction is conditional carries its condition *outside* the
     * instruction list: dynarmic's JIT tests it against CPSR before running anything and
     * jumps to the failed location when it does not hold (A32EmitX64::EmitCondPrelude).
     * The instructions in the block are the unconditional ones, so a dump that does not
     * record the condition cannot be turned back into code that skips them. */
    if (block.GetCondition() != Dynarmic::IR::Cond::AL) {
        std::fprintf(out, "cond %s %s failcycles=%zu\n", cond_name(block.GetCondition()),
                     location_text(Dynarmic::A32::LocationDescriptor{block.ConditionFailedLocation()})
                         .c_str(),
                     block.ConditionFailedCycleCount());
    }
    std::fprintf(out, "term %s\n", TerminalText{}.visit(block.GetTerminal()).c_str());

    index = 0;
    for (const auto& instruction : block.Instructions()) {
        std::string args;
        for (std::size_t arg = 0; arg < instruction.NumArgs(); arg++) {
            args += " " + argument_text(instruction.GetArg(arg), indices);
        }
        std::fprintf(out, "i%zu %s %s uses=%zu side=%d%s\n", index,
                     Dynarmic::IR::GetNameOf(instruction.GetType()).c_str(),
                     Dynarmic::IR::GetNameOf(instruction.GetOpcode()).c_str(),
                     instruction.UseCount(), instruction.MayHaveSideEffects() ? 1 : 0,
                     args.c_str());
        index++;
    }
}

/* ---- --ir-opt: dynarmic's own IR passes, evaluated offline (task 10) --------------------
 *
 * None of the passes runs on the default dump. With `--ir-opt LIST` every reachable block is
 * translated a second time, the named passes are applied in order, and the result is dumped to
 * `--ir-opt-dump FILE` in the same format. `--ir-opt-stats FILE` writes one row per block with
 * the op count after each pass alone and after a few fixed combinations, so a per-pass and a
 * per-function report can be built without re-walking. Nothing here touches the default dump or
 * the walk (the blocks come from a fresh Translate of the same descriptor). */

class OptCallbacks final : public Dynarmic::A32::UserCallbacks {
public:
    explicit OptCallbacks(const Image& image) : image(image) {}
    std::uint8_t MemoryRead8(Dynarmic::A32::VAddr a) override {
        const auto v = image.read_byte(a);
        return v ? *v : 0;
    }
    std::uint16_t MemoryRead16(Dynarmic::A32::VAddr a) override {
        const auto v = image.read_halfword(a);
        return v ? *v : 0;
    }
    std::uint32_t MemoryRead32(Dynarmic::A32::VAddr a) override {
        const auto v = image.read_word(a);
        return v ? *v : 0;
    }
    std::uint64_t MemoryRead64(Dynarmic::A32::VAddr a) override {
        return MemoryRead32(a) | (static_cast<std::uint64_t>(MemoryRead32(a + 4)) << 32);
    }
    void MemoryWrite8(Dynarmic::A32::VAddr, std::uint8_t) override {}
    void MemoryWrite16(Dynarmic::A32::VAddr, std::uint16_t) override {}
    void MemoryWrite32(Dynarmic::A32::VAddr, std::uint32_t) override {}
    void MemoryWrite64(Dynarmic::A32::VAddr, std::uint64_t) override {}
    /* Read-only = inside a loaded segment whose PF_W is clear (the eboot's RX segment, which
     * holds the literal pools). Whether the file bytes equal the relocated runtime bytes is a
     * separate question; see RESULT.md. */
    bool IsReadOnlyMemory(Dynarmic::A32::VAddr a) override {
        queries++;
        for (const auto& seg : image.segments) {
            if (a >= seg.vaddr && a < seg.vaddr + seg.filesz) {
                const bool ro = (seg.flags & 2u) == 0;
                if (ro) {
                    folded++;
                }
                return ro;
            }
        }
        return false;
    }
    void InterpreterFallback(Dynarmic::A32::VAddr, std::size_t) override {}
    void CallSVC(std::uint32_t) override {}
    void ExceptionRaised(Dynarmic::A32::VAddr, Dynarmic::A32::Exception) override {}
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 0; }

    std::uint64_t queries = 0;
    std::uint64_t folded = 0;

private:
    const Image& image;
};

struct OptState {
    bool enabled = false;
    std::string list;                   /* the comma list given to --ir-opt */
    std::FILE* dump = nullptr;
    std::FILE* stats = nullptr;
    OptCallbacks* callbacks = nullptr;
};
OptState g_opt;

bool apply_opt_pass(const std::string& name, Dynarmic::IR::Block& block) {
    namespace O = Dynarmic::Optimization;
    if (name == "polyfill") {
        O::PolyfillPass(block, O::PolyfillOptions{});
    } else if (name == "naming") {
        O::NamingPass(block);
    } else if (name == "getset") {
        O::A32GetSetElimination(block, {});
    } else if (name == "getset-nzc") {      /* what the x64 JIT passes */
        O::A32GetSetElimination(block, {.convert_nz_to_nzc = true});
    } else if (name == "constmem") {
        O::A32ConstantMemoryReads(block, g_opt.callbacks);
    } else if (name == "constprop") {
        O::ConstantPropagation(block);
    } else if (name == "dce") {
        O::DeadCodeElimination(block);
    } else if (name == "identity") {
        O::IdentityRemovalPass(block);
    } else if (name == "verify") {
        O::VerificationPass(block);
    } else {
        return false;
    }
    return true;
}

/* "+" joins passes in a config; "jit" is the x64 backend's order with every optimisation flag on. */
std::vector<std::string> split_list(const std::string& text, char sep) {
    std::vector<std::string> out;
    std::stringstream stream(text);
    std::string item;
    while (std::getline(stream, item, sep)) {
        if (!item.empty()) {
            out.push_back(item);
        }
    }
    return out;
}

std::size_t op_count(const Dynarmic::IR::Block& block) {
    std::size_t n = 0;
    /* Void (an invalidated op) and Identity (a replaced one) stay in the list until the
     * identity-removal pass; they are not ops the emitter would see, so they are not counted. */
    for (const auto& inst : block.Instructions()) {
        if (inst.GetOpcode() != Dynarmic::IR::Opcode::Void &&
            inst.GetOpcode() != Dynarmic::IR::Opcode::Identity) {
            n++;
        }
    }
    return n;
}

std::vector<std::string> expand_config(const std::string& config) {
    std::vector<std::string> passes;
    std::string normalised = config;
    std::replace(normalised.begin(), normalised.end(), ',', '+');
    for (const auto& name : split_list(normalised, '+')) {
        if (name == "jit") {
            for (const char* p : {"polyfill", "naming", "getset-nzc", "dce", "constmem", "constprop",
                                  "dce", "identity", "verify"}) {
                passes.push_back(p);
            }
        } else {
            passes.push_back(name);
        }
    }
    return passes;
}

const std::vector<std::string>& stat_configs() {
    static const std::vector<std::string> configs = {
        "getset", "getset-nzc", "constmem", "constprop", "dce", "identity",
        "getset+dce", "constmem+constprop+dce", "constprop+dce", "jit"};
    return configs;
}

Dynarmic::IR::Block run_config(const std::string& config,
                               const Dynarmic::A32::LocationDescriptor& descriptor,
                               Callbacks& tcb) {
    Dynarmic::IR::Block out = Dynarmic::A32::Translate(
        descriptor, &tcb, Dynarmic::A32::TranslationOptions{});
    for (const auto& pass : expand_config(config)) {
        if (!apply_opt_pass(pass, out)) {
            std::fprintf(stderr, "unknown --ir-opt pass '%s'\n", pass.c_str());
            std::exit(2);
        }
    }
    return out;
}

void opt_process_block(const Function& function, const Dynarmic::A32::LocationDescriptor& descriptor,
                       Callbacks& tcb, const Dynarmic::IR::Block& raw) {
    /* A pass that asserts must be loud, not a "translate fault" that changes the walk. */
    translating = 0;
    if (g_opt.stats != nullptr) {
        std::fprintf(g_opt.stats, "%08x\t%s\t%zu", descriptor.PC(), function.name.c_str(),
                     op_count(raw));
        for (const auto& config : stat_configs()) {
            const auto copy = run_config(config, descriptor, tcb);
            std::fprintf(g_opt.stats, "\t%zu", op_count(copy));
        }
        std::fprintf(g_opt.stats, "\n");
    }
    if (g_opt.dump != nullptr) {
        const auto copy = run_config(g_opt.list, descriptor, tcb);
        dump_ir_block(g_opt.dump, function, descriptor, copy);
    }
    translating = 1;
}

// Translate the single instruction at pc and report whether dynarmic gave it semantics.
// Translating from the instruction's own address is what makes the blame exact: a
// block is only rejected if it raised for *this* pc, never for a later instruction.
bool translate_one(const Image& image, Callbacks& tcb, std::uint32_t pc, bool thumb,
                   Stats& stats, const std::string& function_name, bool verbose) {
    const auto block = Dynarmic::A32::Translate(
        descriptor_for(pc, thumb), &tcb, Dynarmic::A32::TranslationOptions{});
    stats.blocks++;

    std::optional<Dynarmic::A32::Exception> raised;
    for (const auto& instruction : block.Instructions()) {
        if (instruction.GetOpcode() != Opcode::A32ExceptionRaised) {
            continue;
        }
        // arg 0 is the PC the exception was raised at, arg 1 the exception itself.
        const std::uint32_t raised_at = instruction.GetArg(0).GetU32();
        if (verbose) {
            std::printf("      block 0x%08x: %s @ 0x%08x\n", pc,
                        exception_info(instruction.GetArg(1).GetU64()).name, raised_at);
        }
        if (raised_at == pc) {
            raised = static_cast<Dynarmic::A32::Exception>(instruction.GetArg(1).GetU64());
        }
    }
    if (!raised) {
        return true;
    }

    const auto info = exception_info(static_cast<std::uint64_t>(*raised));
    stats.by_exception[info.name]++;
    switch (info.kind) {
    case Kind::RangeEnd:
        stats.range_ends++;
        return true;
    case Kind::Expected:
        stats.expected++;
        return true;
    case Kind::Failure:
        break;
    }

    stats.failures++;
    stats.gap_sites.insert(gap_key(pc, thumb));
    if (verbose || stats.examples.size() < 20) {
        char buf[192];
        std::snprintf(buf, sizeof buf, "    %s  %-24s @ 0x%08x  %-24s (%s)",
                      thumb ? "thumb" : "arm  ", info.name, pc,
                      encoding_of(image, pc, thumb).c_str(), function_name.c_str());
        stats.examples.push_back(buf);
    }
    return false;
}

// A block's instructions are contiguous, and EndLocation is the PC after its last one,
// so the block can be counted (and the frontend's instruction sizes cross-checked) by
// stepping our own way through the image.
void account_block_layout(const Image& image, const Dynarmic::A32::LocationDescriptor& descriptor,
                          const Dynarmic::IR::Block& block, Stats& stats) {
    const std::uint32_t end = Dynarmic::A32::LocationDescriptor{block.EndLocation()}.PC();
    std::uint32_t pc = descriptor.PC();
    while (pc < end) {
        const auto pair = image.read_word(pc & ~3u);
        if (!pair) {
            stats.layout_mismatches++;
            return;
        }
        std::uint32_t size = 4;
        if (descriptor.TFlag()) {
            const auto first = static_cast<std::uint16_t>((pc & 2) ? *pair >> 16 : *pair);
            size = thumb_instruction_size(first);
        }
        pc += size;
        stats.instructions++;
    }
    if (pc != end) {
        stats.layout_mismatches++;
    }
}

// Where control can go after a block, read off its terminal. Indirect branches
// (ReturnToDispatch / PopRSBHint / FastDispatchHint) yield nothing: their target is a
// register value, which is why this walk is a lower bound on what the game executes.
struct Successors : boost::static_visitor<> {
    explicit Successors(std::vector<Dynarmic::A32::LocationDescriptor>& out) : out(out) {}

    void operator()(const Dynarmic::IR::Term::Invalid&) const {}
    void operator()(const Dynarmic::IR::Term::Interpret& t) const { out.emplace_back(t.next); }
    void operator()(const Dynarmic::IR::Term::ReturnToDispatch&) const {}
    void operator()(const Dynarmic::IR::Term::LinkBlock& t) const { out.emplace_back(t.next); }
    void operator()(const Dynarmic::IR::Term::LinkBlockFast& t) const { out.emplace_back(t.next); }
    void operator()(const Dynarmic::IR::Term::PopRSBHint&) const {}
    void operator()(const Dynarmic::IR::Term::FastDispatchHint&) const {}
    void operator()(const Dynarmic::IR::Term::If& t) const {
        boost::apply_visitor(*this, t.then_);
        boost::apply_visitor(*this, t.else_);
    }
    void operator()(const Dynarmic::IR::Term::CheckBit& t) const {
        boost::apply_visitor(*this, t.then_);
        boost::apply_visitor(*this, t.else_);
    }
    void operator()(const Dynarmic::IR::Term::CheckHalt& t) const {
        boost::apply_visitor(*this, t.else_);
    }

    std::vector<Dynarmic::A32::LocationDescriptor>& out;
};

/* Recursive descent over the block graph dynarmic describes.
 *
 * The graph is not just the branch targets, and the reason is calls. A call's terminal
 * goes to the callee, the callee's own terminal returns to a *location* - so the caller's
 * continuation is not on any successor edge and has to come out of the IR:
 *
 *   - `PushRSB`'s argument is that return location, exactly: a whole location, PC plus the
 *     CPSR bits that decide what the code there means. The frontend emits it for every call
 *     it knows the return address of. Lifting a function without its call continuations is
 *     not enough to run it, because the dispatcher looks blocks up by exact location: a
 *     return into the middle of a caller's block finds nothing. Chains of calls make this
 *     recursive, so this is a worklist to a fixed point, not two passes of it.
 *   - immediates written to PC (BX, MOV pc) and the LR writes that are not a call's.
 *
 * Those immediates are the *fallback*: a data constant that happens to be written to LR is
 * not code, and translating it produces junk - junk that dynarmic's own assertions can
 * reject. So the walk carries a trust bit per block. A block reached from the census, or
 * via a `PushRSB` return location inside a trusted block, may contribute more roots; a block
 * reached any other way (`--roots FILE`, a PC/immediate guess) is lifted but contributes
 * nothing, so one guess cannot cascade into a walk through a literal pool.
 *
 * `--follow-roots` turns the IR reading on (it is off by default: a plain linear+reachable
 * verdict does not need it). `--roots FILE` seeds the walk with addresses a *run* asked
 * for - evidence that those addresses are code, but not evidence about their contents.
 *
 * Successors are followed wherever they lead, so `--ir-dump` produces the block list the
 * lifter needs, not just the blocks inside the Ghidra function boundaries.
 */
/* A block to translate: whether it may contribute roots of its own (`trusted`), and
 * whether anything in the chain that reached it was a guess (`guessed` - a pointer
 * table, an address a run asked for, an immediate written to LR/PC). The second flag is
 * what keeps the A13 verdict meaningful: the census walk over the terminals is the
 * measurement, so a byte that does not decode inside a chain that started at a guess is
 * a guess that was not code, and is named as such rather than counted as a frontend
 * gap. Blocks reached from the census alone are held to the strict standard. */
struct WorkItem {
    Dynarmic::A32::LocationDescriptor descriptor;
    bool trusted;
    bool guessed;
};

/* Resolve Thumb TBB/TBH table branches statically and seed each case target as a root.
 * In Thumb-2, TBB and TBH encode a PC-relative jump table: base = PC (which is p + 4
 * in Thumb mode). Each entry is an unsigned offset from base in units of 2 bytes.
 * Scanning for these encodings and following their tables reveals switch case targets
 * that are otherwise unreachable because the switch index register is dynamic.
 *
 * The table is not clipped to the owning census function. Ghidra frequently ends a
 * function at the TBB/TBH instruction itself (function_end == p + 4), which rejects every
 * case target, and leaves switch helpers outside the census altogether. What bounds a
 * match instead is the entry: zero ends the table, a TBH offset above 0x2000 (0x4000
 * bytes) is past any switch, and the target has to be executable with a readable word.
 * A byte scan of the text segment also matches data (constant pools and rodata share the
 * segment), so the seeded roots are marked guessed and a false one is dropped by the walk.
 * Measured on 01.04: 463 sites, 3,927 case targets. (docs/notes/walk-convergence.md, section 6) */
void seed_table_branches(const Image& image, std::set<std::uint64_t>& seed_hashes,
                         std::vector<WorkItem>& work, Stats& stats) {
    for (const auto& seg : image.segments) {
        if ((seg.flags & 1u) == 0 || seg.filesz < 4) {
            continue;
        }
        for (std::size_t off = 0; off + 4 <= seg.filesz; off += 2) {
            const std::uint16_t hw1 = static_cast<std::uint16_t>(seg.data[off]) |
                                      (static_cast<std::uint16_t>(seg.data[off + 1]) << 8);
            if (hw1 != 0xE8DF) {
                continue;
            }
            const std::uint16_t hw2 = static_cast<std::uint16_t>(seg.data[off + 2]) |
                                      (static_cast<std::uint16_t>(seg.data[off + 3]) << 8);
            const bool is_tbb = (hw2 & 0xFFF0) == 0xF000;
            const bool is_tbh = (hw2 & 0xFFF0) == 0xF010;
            if (!is_tbb && !is_tbh) {
                continue;
            }

            const std::uint32_t p = seg.vaddr + static_cast<std::uint32_t>(off);
            const std::uint32_t base = p + 4;
            for (std::size_t i = 0; i < 256; i++) {
                std::uint32_t entry = 0;
                if (is_tbb) {
                    const auto b = image.read_byte(base + static_cast<std::uint32_t>(i));
                    if (!b) {
                        break;
                    }
                    entry = *b;
                } else {
                    const auto hw = image.read_halfword(base + static_cast<std::uint32_t>(2 * i));
                    if (!hw) {
                        break;
                    }
                    entry = *hw;
                }

                if (entry == 0 || (is_tbh && entry > 0x2000)) {
                    break;              /* the table ended */
                }
                const std::uint32_t target = base + 2u * entry;
                if (!image.executable(target) || !image.read_word(target & ~3u)) {
                    break;              /* this match was data, not a table */
                }

                seed_hashes.insert(descriptor_for(target, true).UniqueHash());
                work.push_back({descriptor_for(target, true), true, true});
                stats.table_branch_roots++;
            }
        }
    }
}

/* MOVW Rd, #low followed by MOVT Rd, #high builds a code pointer that appears nowhere in
 * the image as a word. The compiler interleaves registers in a static initialiser -
 *
 *   MOVW r1, #0x6954 / MOVW r2, #0x9373 / MOVW r3, #0x9369
 *   MOVT r1, #0x814e / MOVT r2, #0x812d / MOVT r3, #0x812d
 *
 * - so the halves have to be paired per Rd, not per adjacent instruction. MOVW/MOVT are
 * Thumb-2 only (hw2 bit 15 clear, which is what keeps the ARM encodings out), and a pair
 * counts only when the two instructions are close: an initialiser writes and completes a
 * register within a few instructions, while a register reused much later would pair with a
 * stale low half. 2,279 Thumb pointers in the 01.04 text segment come out of this,
 * including the .init_array constructors' targets a run stopped on (ANOM-028). */
void seed_movw_movt_code_pointers(const Image& image, std::set<std::uint64_t>& seed_hashes,
                                  std::vector<WorkItem>& work, Stats& stats) {
    for (const auto& seg : image.segments) {
        if ((seg.flags & 1u) == 0 || seg.filesz < 4) {
            continue;
        }
        std::uint16_t low16[16] = {};
        std::uint32_t low_off[16] = {};
        bool have_low[16] = {};
        for (std::size_t off = 0; off + 4 <= seg.filesz; off += 2) {
            const std::uint16_t hw1 = static_cast<std::uint16_t>(seg.data[off]) |
                                      (static_cast<std::uint16_t>(seg.data[off + 1]) << 8);
            const std::uint16_t hw2 = static_cast<std::uint16_t>(seg.data[off + 2]) |
                                      (static_cast<std::uint16_t>(seg.data[off + 3]) << 8);
            const std::uint32_t rd = (hw2 >> 8) & 0xFu;
            if (rd == 13 || rd == 15 || (hw2 & 0x8000) != 0) {
                continue;               /* SP/PC or an ARM encoding: not a Thumb-2 MOVW/MOVT */
            }
            /* imm4:i:imm3:imm8 - the 16-bit immediate is split across the two halfwords. */
            const std::uint16_t imm16 = static_cast<std::uint16_t>(
                ((hw1 & 0xFu) << 12) | (((hw1 >> 10) & 1u) << 11) |
                (((hw2 >> 12) & 7u) << 8) | (hw2 & 0xFFu));
            const std::uint32_t p = seg.vaddr + static_cast<std::uint32_t>(off);
            if ((hw1 & 0xFBF0) == 0xF240) {
                low16[rd] = imm16;
                low_off[rd] = p;
                have_low[rd] = true;
                continue;
            }
            if ((hw1 & 0xFBF0) != 0xF2C0 || !have_low[rd] || p - low_off[rd] > 64) {
                continue;
            }
            const std::uint32_t value =
                (static_cast<std::uint32_t>(imm16) << 16) | low16[rd];
            if ((value & 1u) == 0 || !image.executable(value & ~1u)) {
                continue;               /* bit 0 clear: an ARM pointer or data, not Thumb code */
            }
            seed_hashes.insert(descriptor_for(value & ~1u, true).UniqueHash());
            work.push_back({descriptor_for(value & ~1u, true), true, true});
            stats.movw_movt_roots++;
        }
    }
}

void walk_reachable(const Image& image, Callbacks& tcb, const std::vector<Function>& functions,
                    Stats& stats, bool verbose, std::FILE* ir_out = nullptr,
                    const std::vector<std::pair<std::uint32_t, bool>>& extra_roots = {},
                    bool follow_immediate_roots = false,
                    const std::vector<std::pair<std::uint32_t, std::uint32_t>>& pointer_tables = {}) {
    const CensusIndex census{functions};
    std::set<std::uint64_t> visited;
    std::set<std::uint64_t> seed_hashes;
    for (const auto& [address, thumb] : extra_roots) {
        seed_hashes.insert(descriptor_for(address, thumb).UniqueHash());
    }
    /* Two worklists, drained in order: everything reachable from the census (and through
     * the exact return locations it leads to) is walked to the end before a single guessed
     * root is lifted. The order matters because a block contributes roots at most once
     * (the `visited` set), so a location must not be visited as a guess before its real
     * arrival is known - otherwise its call continuations are lost with it. */
    std::vector<WorkItem> work[2];      // 0 = trusted, 1 = guessed
    std::vector<WorkItem> pending;

    for (const auto& function : functions) {
        work[0].push_back({descriptor_for(function.address, function.thumb), true, false});
    }
    for (const auto& [address, thumb] : extra_roots) {
        /* Trusted as code: a run reached this address, so it is a real instruction
         * boundary, and following what its block says is how a chain of calls is walked
         * past its first link. (The driver records one address per missing stretch, not
         * every halfword it stepped over, so these are block starts rather than guesses.) */
        work[0].push_back({descriptor_for(address, thumb), true, true});
    }
    /* Tables of function pointers the module walks itself. Its startup loop is the clearest
     * case: `module_start` reads [0x81520000, 0x81530318) in APP_VER 01.00 (01.04 uses 0x81519000..0x8153fae0 and 0x81000000..0x815181e8, see the Makefile --pointer-table lines) four bytes at a time and `blx`es
     * every non-zero entry, so each word is either a function the module is about to call
     * or data that happens to be in the same segment. `blx` reads the instruction set from
     * bit 0, and so does this: an entry with bit 0 set is a Thumb function. For this image
     * that is 745 of 975 in-segment entries - 737 distinct functions, 335 of which the
     * census does not have at all, and which is where a run's "missing block" reports kept
     * landing. The other 230 entries are data (string and structure pointers), and how many
     * were skipped that way is in the report. */
    for (const auto& [start, end] : pointer_tables) {
        for (std::uint32_t address = start; address + 4 <= end; address += 4) {
            const auto word = image.read_word(address);
            if (!word || *word == 0) {
                continue;
            }
            if ((*word & 1u) == 0) {
                stats.table_skipped++;
                continue;
            }
            const std::uint32_t target = *word & ~1u;
            if (!image.executable(target) || !image.read_word(target & ~3u)) {
                stats.table_skipped++;
                continue;
            }
            /* Registered as a seed, so a table entry that is not code after all - a
             * pointer into a jump table or a string that happens to look like one - is
             * dropped and named rather than counted against the frontend's coverage. */
            seed_hashes.insert(descriptor_for(target, true).UniqueHash());
            work[0].push_back({descriptor_for(target, true), true, true});
            stats.table_roots++;
        }
    }

    /* Jump tables (TBB / TBH) in executable code: resolve case targets statically and seed
     * them as roots so blocks reachable only through dynamic table branches are lifted. */
    seed_table_branches(image, seed_hashes, work[0], stats);
    /* Thumb code pointers built from a MOVW/MOVT pair rather than stored as a word. */
    seed_movw_movt_code_pointers(image, seed_hashes, work[0], stats);

    while (!work[0].empty() || !work[1].empty()) {
        const int level = work[0].empty() ? 1 : 0;
        const WorkItem item = work[level].back();
        work[level].pop_back();
        const auto descriptor = item.descriptor;

        const std::uint32_t pc = descriptor.PC();
        fault_pc = (std::sig_atomic_t)pc;
        if (pc % 2 != 0 || !image.read_word(pc & ~3u) || !image.executable(pc)) {
            continue;                       // not in executable memory: not code
        }
        // A block is identified by PC *and* the CPSR bits that change what the code there
        // means: the same PC inside an IT block is a different block.
        if (!visited.insert(descriptor.UniqueHash()).second) {
            continue;
        }

        const Function* owner = census.owner(pc);
        if (owner == nullptr) {
            stats.outside_census++;
            stats.outside_addresses.insert(pc);
            if (stats.outside_addresses.size() <= 20) {
                std::printf("  block outside every census range: 0x%08x (%s)%s\n", pc,
                            descriptor.TFlag() ? "thumb" : "arm",
                            item.trusted ? "" : " (found by reading the IR)");
            }
        }

        if (verbose) {
            std::fprintf(stderr, "  translating 0x%08x %s\n", pc,
                         descriptor.TFlag() ? "thumb" : "arm");
        }
        /* Everything below runs under the trap, not just the translation. dynarmic's
         * frontend is not the only code that junk bytes can surprise: reading the IR of a
         * block that is not code can fault too (a wild jump through a terminal the frontend
         * left half-built, for one), and a walk that dies on one bad address in a list of
         * thousands is not a tool. A block that trips anywhere in here is not code. */
        translating = 1;
        if (sigsetjmp(translate_recovery, 1) != 0) {
            translating = 0;
            stats.translate_faults++;
            pending.clear();
            if (item.guessed || seed_hashes.count(descriptor.UniqueHash()) != 0) {
                stats.roots_undecodable++;
                if (stats.dropped_roots.size() < 20) {
                    stats.dropped_roots.push_back(pc);
                }
            } else {
                stats.failures++;
                stats.gap_sites.insert(gap_key(pc, descriptor.TFlag()));
            }
            continue;
        }
        const ClearTranslating clear_translating;
        const auto owned_block = Dynarmic::A32::Translate(
            descriptor, &tcb, Dynarmic::A32::TranslationOptions{});
        const bool decodes = block_decodes_own_pc(owned_block, pc);
        if (!decodes) {
            if (item.guessed || seed_hashes.count(descriptor.UniqueHash()) != 0) {
                /* A seed that turned out not to be code: reported, not held against the
                 * frontend's coverage. */
                stats.roots_undecodable++;
                if (stats.dropped_roots.size() < 20) {
                    stats.dropped_roots.push_back(pc);
                }
            } else {
                /* A block the census walk believes in and the frontend cannot translate:
                 * a real question about coverage. */
                stats.failures++;
                stats.gap_sites.insert(gap_key(pc, descriptor.TFlag()));
                if (stats.examples.size() < 20) {
                    char buf[192];
                    std::snprintf(buf, sizeof buf, "    %s  %-24s @ 0x%08x  %-24s (%s)",
                                  descriptor.TFlag() ? "thumb" : "arm  ", "UndefinedInstruction",
                                  pc, encoding_of(image, pc, descriptor.TFlag()).c_str(),
                                  owner != nullptr ? owner->name.c_str() : "outside");
                    stats.examples.push_back(buf);
                }
            }
            continue;
        }
        const auto& block = owned_block;
        stats.blocks++;
        if (ir_out != nullptr) {
            dump_ir_block(ir_out, owner != nullptr ? *owner : outside_function(pc), descriptor,
                          block);
            if (g_opt.enabled) {
                opt_process_block(owner != nullptr ? *owner : outside_function(pc), descriptor,
                                  tcb, block);
            }
        }

        account_block_layout(image, descriptor, block, stats);

        std::vector<Dynarmic::A32::LocationDescriptor> successors;
        boost::apply_visitor(Successors{successors}, block.GetTerminal());

        /* A conditional block can be *skipped*: when its condition fails, execution resumes
         * at the failed location, which sits in the middle of an IT block where no terminal
         * points. That block has to be lifted too, or the emitted guard has nothing to jump
         * to and the run stops on "no lifted block". */
        if (block.HasConditionFailedLocation()) {
            successors.emplace_back(
                Dynarmic::A32::LocationDescriptor{block.ConditionFailedLocation()});
        }

        /* Roots the IR knows about: push them as if they were branch targets. */
        for (const auto& instruction : block.Instructions()) {
            const auto opcode = instruction.GetOpcode();
            if (!follow_immediate_roots) {
                break;                      /* see the note above: opt-in only */
            }
            if (!item.trusted) {
                break;                      /* a guessed block does not contribute guesses */
            }
            if (opcode == Opcode::PushRSB) {
                /* The argument is not a call target but the *return location*: a whole
                 * location (PC plus the CPSR bits that decide what the code there means),
                 * statically known, so it needs no guessing about its mode. This is the
                 * only source for a call's continuation - a call's own terminal goes to
                 * the callee - which is why lifting a function is not enough to run it:
                 * the dispatcher looks blocks up by exact location, so a return into the
                 * middle of the caller's block would find nothing. It is exact, so its
                 * block may contribute roots of its own: a chain of calls is followed to
                 * the end of the chain, not one call deep. */
                const auto return_location = Dynarmic::A32::LocationDescriptor{
                    Dynarmic::IR::LocationDescriptor{instruction.GetArg(0).GetImmediateAsU64()}};
                if (!image.executable(return_location.PC()) ||
                    !image.read_word(return_location.PC() & ~3u) ||
                    (!return_location.TFlag() && (return_location.PC() & 3u) != 0)) {
                    stats.roots_rejected++;
                    continue;
                }
                if (verbose) {
                    std::fprintf(stderr, "  root 0x%08x %s return from 0x%08x\n",
                                 return_location.PC(),
                                 return_location.TFlag() ? "thumb" : "arm", pc);
                }
                /* Trusted for lifting - a return location is exact and its block should
                 * contribute roots - but `guessed` for the verdict, because a return address
                 * inside a function Ghidra invented in a data region still lands in data. */
                pending.push_back({return_location, true, true});
                stats.call_returns++;
                continue;
            }
            // Which argument holds the address, and whether it carries a Thumb bit.
            std::size_t value_index = 0;
            bool carries_thumb_bit = false;
            switch (opcode) {
            case Opcode::A32SetRegister: {
                // A write to PC is a branch: there is no separate IR opcode for it.
                const auto reg = instruction.GetArg(0).GetA32RegRef();
                if (reg == Dynarmic::A32::Reg::R14) {
                    carries_thumb_bit = true;
                } else if (reg != Dynarmic::A32::Reg::R15) {
                    continue;
                }
                value_index = 1;
                break;
            }
            case Opcode::A32BXWritePC:
                carries_thumb_bit = true;
                break;
            default:
                continue;
            }
            if (!instruction.GetArg(value_index).IsImmediate()) {
                continue;                   // only immediates: a computed PC stays unknown
            }
            const std::uint32_t value =
                static_cast<std::uint32_t>(instruction.GetArg(value_index).GetImmediateAsU64());
            // Guest code lives high in the 32-bit space (0x81000000 and up), so the
            // only useful filter is that the target is inside loaded memory - which the
            // read below checks - plus a floor for the obviously-not-an-address values.
            if (value < 0x1000u) {
                continue;
            }
            /* An LR written by BL, and a BX/BLX target, carry the Thumb bit in bit 0; a
             * plain PC write keeps the block's mode (MOV to PC does not switch sets). */
            const bool thumb = carries_thumb_bit ? (value & 1u) != 0 : descriptor.TFlag();
            /* Only code: inside executable memory, aligned the way the mode demands
             * (ARM instructions are 4-byte aligned; a misaligned ARM target is not an
             * address at all), and somewhere the census implies code lives. */
            const std::uint32_t target = thumb ? (value & ~1u) : (value & ~3u);
            if (!thumb && (value & 3u) != 0) {
                stats.roots_rejected++;
                continue;
            }
            if (!image.read_word(target & ~3u) || !image.executable(target) ||
                !census.plausible(target)) {
                stats.roots_rejected++;
                continue;
            }
            if (verbose) {
                std::fprintf(stderr, "  root 0x%08x %s from 0x%08x %s\n", target,
                             thumb ? "thumb" : "arm", pc,
                             descriptor.TFlag() ? "thumb" : "arm");
            }
            /* A guess: it may be data that happens to look like an address, so its block
             * is lifted but contributes nothing further. */
            pending.push_back({descriptor_for(target, thumb), false, true});
            stats.extra_roots++;
        }

        for (const auto& successor : successors) {
            if (visited.find(successor.UniqueHash()) == visited.end()) {
                work[level].push_back({successor, item.trusted, item.guessed});
            }
        }
        for (const auto& item_to_add : pending) {
            work[item_to_add.trusted ? 0 : 1].push_back(item_to_add);
        }
        pending.clear();

        for (const auto& instruction : block.Instructions()) {
            if (instruction.GetOpcode() != Opcode::A32ExceptionRaised) {
                continue;
            }
            // Straight-line code from here, so the PC in arg 0 is reachable too, whether it
            // is this block's first instruction or a later one.
            const std::uint32_t raised_at = instruction.GetArg(0).GetU32();
            const bool thumb = descriptor.TFlag();
            const auto info = exception_info(instruction.GetArg(1).GetU64());
            stats.by_exception[info.name]++;
            switch (info.kind) {
            case Kind::RangeEnd:
                stats.range_ends++;
                break;
            case Kind::Expected:
                stats.expected++;
                break;
            case Kind::Failure:
                if (stats.gap_sites.insert(gap_key(raised_at, thumb)).second) {
                    stats.failures++;
                    if (verbose || stats.examples.size() < 20) {
                        char buf[192];
                        std::snprintf(buf, sizeof buf, "    %s  %-24s @ 0x%08x  %-24s (%s)",
                                      thumb ? "thumb" : "arm  ", info.name, raised_at,
                                      encoding_of(image, raised_at, thumb).c_str(),
                                      owner != nullptr ? owner->name.c_str() : "outside");
                        stats.examples.push_back(buf);
                    }
                }
                break;
            }
        }
    }
}

// The census CSV is address,name,mode,size,thunk,name_source. C++ demangled names contain
// commas (libc's std::_codecvt<char,char,...>), so the name is whatever sits between the
// address and the last four fields rather than a single comma-delimited one.
std::vector<std::string> split_csv(const std::string& line) {
    std::vector<std::string> fields;
    std::string field;
    bool quoted = false;
    for (const char c : line) {
        if (c == '"') {
            quoted = !quoted;
        } else if (c == ',' && !quoted) {
            fields.push_back(field);
            field.clear();
        } else {
            field.push_back(c);
        }
    }
    fields.push_back(field);
    return fields;
}

bool parse_u32(const std::string& text, int base, std::uint32_t& out) {
    if (text.empty()) {
        return false;
    }
    char* end = nullptr;
    const unsigned long value = std::strtoul(text.c_str(), &end, base);
    if (end == text.c_str() || *end != '\0' || value > 0xFFFFFFFFul) {
        return false;
    }
    out = static_cast<std::uint32_t>(value);
    return true;
}

std::vector<Function> load_functions(const char* path, std::size_t& skipped) {
    std::vector<Function> functions;
    std::ifstream in(path);
    std::string line;
    std::getline(in, line);                 // header
    while (std::getline(in, line)) {
        if (line.empty()) {
            continue;
        }
        auto fields = split_csv(line);
        if (fields.size() < 6) {
            skipped++;
            continue;
        }
        const auto tail = fields.size();
        Function f{};
        std::uint32_t size = 0;
        if (!parse_u32(fields[0], 16, f.address) ||
            !parse_u32(fields[tail - 3], 10, size)) {   // size is decimal, per VitaCensus
            skipped++;
            continue;
        }
        f.name = fields[1];
        for (std::size_t i = 2; i < tail - 4; i++) {
            f.name += "," + fields[i];
        }
        f.thumb = fields[tail - 4] == "thumb";
        f.size = size;
        functions.push_back(std::move(f));
    }
    return functions;
}

}  // namespace

int main(int argc, char** argv) {
    for (const int signal_number : {SIGABRT, SIGSEGV, SIGBUS, SIGILL, SIGFPE}) {
        struct sigaction action = {};
        action.sa_sigaction = on_translate_fault;
        action.sa_flags = SA_SIGINFO;
        sigaction(signal_number, &action, nullptr);
    }
    if (argc < 3) {
        std::fprintf(stderr,
                 "usage: %s <elf> <functions.csv> [--limit N] [--verbose] [--dump ADDR]\n"
                 "       [--linear] [--reachable]   (default: both walks)\n"
                 "       --ir-dump FILE            (write every reachable block's IR)\n"
                 "       --ir-opt LIST --ir-opt-dump FILE [--ir-opt-stats FILE]\n"
                 "                                 (also run dynarmic IR passes, comma list of\n"
                 "                                  polyfill,naming,getset,getset-nzc,constmem,\n"
                 "                                  constprop,dce,identity,verify, or jit; '+' joins)\n"
                 "       --roots FILE              (seed the walk with addresses a run needed)\n"
                 "       --follow-roots            (also treat immediates written to LR/PC as\n"
                 "                                  code addresses: off by default, see notes)\n"
                 "       --pointer-table START END (lift every non-null function pointer in a\n"
                 "                                  table the module itself walks, hex, repeatable)\n"
                 "       --strict                  (exit non-zero on any decode failure, even in a\n"
                 "                                  production walk; the gate invocation is strict\n"
                 "                                  by default)\n",
                 argv[0]);
        return 2;
    }
    std::size_t limit = 0;
    bool verbose = false;
    bool linear = false;
    bool reachable = false;
    const char* ir_dump = nullptr;
    const char* ir_opt_dump = nullptr;
    const char* ir_opt_stats = nullptr;
    const char* roots_path = nullptr;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pointer_tables;
    bool follow_roots = false;
    bool strict = false;
    bool ir_dump_production = false;
    std::optional<std::uint32_t> dump;
    for (int i = 3; i < argc; i++) {
        if (std::strcmp(argv[i], "--limit") == 0 && i + 1 < argc) {
            limit = std::stoul(argv[++i]);
        } else if (std::strcmp(argv[i], "--verbose") == 0) {
            verbose = true;
        } else if (std::strcmp(argv[i], "--dump") == 0 && i + 1 < argc) {
            dump = static_cast<std::uint32_t>(std::stoul(argv[++i], nullptr, 16));
        } else if (std::strcmp(argv[i], "--roots") == 0 && i + 1 < argc) {
            roots_path = argv[++i];
        } else if (std::strcmp(argv[i], "--pointer-table") == 0 && i + 2 < argc) {
            /* Two separate statements: `argv[++i]` twice in one expression is unspecified
             * order, and GCC evaluates arguments right to left, which silently swapped the
             * range and lifted nothing. */
            const std::uint32_t start =
                static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 16));
            const std::uint32_t end =
                static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 16));
            pointer_tables.emplace_back(start, end);
        } else if (std::strcmp(argv[i], "--follow-roots") == 0) {
            follow_roots = true;
        } else if (std::strcmp(argv[i], "--ir-dump") == 0 && i + 1 < argc) {
            ir_dump = argv[++i];
        } else if (std::strcmp(argv[i], "--ir-opt") == 0 && i + 1 < argc) {
            g_opt.enabled = true;
            g_opt.list = argv[++i];
        } else if (std::strcmp(argv[i], "--ir-opt-dump") == 0 && i + 1 < argc) {
            ir_opt_dump = argv[++i];
        } else if (std::strcmp(argv[i], "--ir-opt-stats") == 0 && i + 1 < argc) {
            ir_opt_stats = argv[++i];
        } else if (std::strcmp(argv[i], "--linear") == 0) {
            linear = true;
        } else if (std::strcmp(argv[i], "--strict") == 0) {
            strict = true;
        } else if (std::strcmp(argv[i], "--reachable") == 0) {
            reachable = true;
        }
    }

    if (ir_dump != nullptr) {
        ir_dump_production = true;
        if (linear) {
            std::fprintf(stderr, "--ir-dump cannot be combined with --linear\n");
            return 2;
        }
        reachable = true;
    } else if (!linear && !reachable) {
        linear = reachable = true;
    }

    Image image;
    if (!image.load(argv[1])) {
        return 1;
    }
    std::size_t skipped = 0;
    const auto functions = load_functions(argv[2], skipped);
    std::printf("image: %s (%zu loaded segments)\n", argv[1], image.segments.size());
    std::printf("functions: %zu from %s", functions.size(), argv[2]);
    if (skipped) {
        std::printf(" (%zu rows skipped)", skipped);
    }
    std::printf("\n");

    Callbacks tcb{image};
    OptCallbacks opt_callbacks{image};
    Stats stats;
    if (g_opt.enabled) {
        if (ir_dump == nullptr) {
            std::fprintf(stderr, "--ir-opt needs --ir-dump (the opt dump rides on the same walk)\n");
            return 2;
        }
        g_opt.callbacks = &opt_callbacks;
        if (ir_opt_dump != nullptr) {
            g_opt.dump = std::fopen(ir_opt_dump, "w");
        }
        if (ir_opt_stats != nullptr) {
            g_opt.stats = std::fopen(ir_opt_stats, "w");
        }
    }

    if (dump) {
        const Function* owner = nullptr;
        for (const auto& f : functions) {
            if (*dump >= f.address && *dump < f.address + f.size) {
                owner = &f;
            }
        }
        if (!owner) {
            std::fprintf(stderr, "0x%08x is not inside any function in the census\n", *dump);
            return 1;
        }
        const auto block = Dynarmic::A32::Translate(
            descriptor_for(*dump, owner->thumb), &tcb, Dynarmic::A32::TranslationOptions{});
        std::printf("block at 0x%08x (%s) in %s\n", *dump, owner->thumb ? "thumb" : "arm",
                    owner->name.c_str());
        std::printf("  start 0x%08x  end 0x%08x\n",
                    Dynarmic::A32::LocationDescriptor{block.Location()}.PC(),
                    Dynarmic::A32::LocationDescriptor{block.EndLocation()}.PC());
        std::printf("%s", Dynarmic::IR::DumpBlock(block).c_str());
        return 0;
    }
    std::vector<std::pair<std::uint32_t, bool>> extra_roots;
    if (roots_path != nullptr) {
        std::ifstream roots(roots_path);
        std::string line;
        while (std::getline(roots, line)) {
            if (line.empty() || line[0] == '#') {
                continue;
            }
            std::stringstream stream(line);
            std::string address, mode;
            stream >> address >> mode;
            std::uint32_t value = 0;
            if (!parse_u32(address, 16, value)) {
                continue;
            }
            extra_roots.emplace_back(value & ~1u, mode == "thumb");
        }
        std::printf("extra roots: %zu from %s\n", extra_roots.size(), roots_path);
    }

    Stats linear_stats;
    Stats reachable_stats;
    if (linear) {
        std::size_t processed = 0;
        for (const auto& f : functions) {
            if (limit && processed >= limit) {
                break;
            }
            processed++;
            std::uint32_t pc = f.address;
            const std::uint32_t end = f.address + f.size;
            while (pc < end) {
                const auto word = image.read_word(pc);
                if (!word) {
                    break;
                }
                const std::uint32_t size = f.thumb ? thumb_instruction_size(*word) : 4;
                if (pc + size > end) {
                    break;
                }
                linear_stats.instructions++;
                translate_one(image, tcb, pc, f.thumb, linear_stats, f.name, verbose);
                pc += size;
            }
        }
    }
    std::FILE* ir_file = nullptr;
    if (ir_dump != nullptr) {
        ir_file = std::fopen(ir_dump, "w");
        if (ir_file == nullptr) {
            std::fprintf(stderr, "cannot write %s\n", ir_dump);
            return 1;
        }
    }
    if (reachable) {
        walk_reachable(image, tcb, functions, reachable_stats, verbose, ir_file, extra_roots,
                       follow_roots, pointer_tables);
    }
    if (ir_file != nullptr) {
        std::fclose(ir_file);
    }
    if (g_opt.dump != nullptr) {
        std::fclose(g_opt.dump);
    }
    if (g_opt.stats != nullptr) {
        std::fclose(g_opt.stats);
    }
    if (g_opt.enabled) {
        std::printf("ir-opt constmem: %llu IsReadOnlyMemory queries, %llu answered read-only (all configs, all runs)\n",
                    (unsigned long long)opt_callbacks.queries,
                    (unsigned long long)opt_callbacks.folded);
    }

    const auto report = [](const char* title, const Stats& stats, bool linear_walk) {
        std::printf("\n=== %s ===\n", title);
        if (linear_walk) {
            std::printf("instructions translated : %llu in %llu blocks\n",
                        (unsigned long long)stats.instructions,
                        (unsigned long long)stats.blocks);
        } else {
            std::printf("instructions reached    : %llu in %llu blocks\n",
                        (unsigned long long)stats.instructions,
                        (unsigned long long)stats.blocks);
            std::printf("block layout self-check : %llu mismatches\n",
                        (unsigned long long)stats.layout_mismatches);
            std::printf("blocks no census claims : %llu (in %zu distinct addresses)\n",
                        (unsigned long long)stats.outside_census,
                        stats.outside_addresses.size());
            std::printf("roots read from the IR  : %llu (%llu rejected as unmapped)\n",
                        (unsigned long long)stats.extra_roots,
                        (unsigned long long)stats.roots_rejected);
            std::printf("call continuations      : %llu (return locations from PushRSB)\n",
                        (unsigned long long)stats.call_returns);
            std::printf("pointer-table roots     : %llu (%llu entries skipped: not Thumb code)\n",
                        (unsigned long long)stats.table_roots,
                        (unsigned long long)stats.table_skipped);
            std::printf("table-branch roots      : %llu\n",
                        (unsigned long long)stats.table_branch_roots);
            std::printf("MOVW/MOVT code pointers : %llu\n",
                        (unsigned long long)stats.movw_movt_roots);
            std::printf("seeded roots undecodable: %llu\n",
                        (unsigned long long)stats.roots_undecodable);
            std::printf("blocks refused          : %llu (the frontend asserted or faulted)\n",
                        (unsigned long long)stats.translate_faults);
        }
        std::printf("undecodable             : %llu\n", (unsigned long long)stats.failures);
        std::printf("expected exceptions     : %llu (raise occurrences)\n",
                    (unsigned long long)stats.expected);
        std::printf("range ends (no code)    : %llu\n", (unsigned long long)stats.range_ends);
        if (!stats.by_exception.empty()) {
            std::printf("by exception:\n");
            for (const auto& [name, count] : stats.by_exception) {
                std::printf("    %-26s %llu\n", name.c_str(), (unsigned long long)count);
            }
        }
        if (!stats.examples.empty()) {
            std::printf("examples:\n");
            for (const auto& example : stats.examples) {
                std::printf("%s\n", example.c_str());
            }
        }
        if (!stats.dropped_roots.empty()) {
            std::printf("roots dropped (a run asked for these, their block does not decode):\n");
            for (const auto pc : stats.dropped_roots) {
                std::printf("    0x%08x\n", pc);
            }
        }
    };
    if (linear) {
        report("linear walk (every byte the census claims is code)", linear_stats, true);
    }
    if (reachable) {
        report("reachable walk (recursive descent from each function entry)", reachable_stats,
               false);
    }

    int status = 0;
    if (linear && reachable) {
        std::size_t reachable_gaps = 0;
        for (const auto key : linear_stats.gap_sites) {
            const bool reached = reachable_stats.gap_sites.count(key) != 0;
            if (reached) {
                reachable_gaps++;
                std::printf("\nreachable gap: %s 0x%08x\n", key_thumb(key) ? "thumb" : "arm",
                            key_pc(key));
            }
        }
        std::printf("\n=== verdict ===\n");
        std::printf("linear-only gap sites  : %zu of %zu (the rest are unreachable bytes)\n",
                    linear_stats.gap_sites.size() - reachable_gaps,
                    linear_stats.gap_sites.size());
        std::printf("reachable gap sites    : %zu\n", reachable_stats.gap_sites.size());
        std::printf("%s\n", reachable_stats.gap_sites.empty()
                                ? "PASS: every reachable instruction has dynarmic semantics"
                                : "FAIL: reachable instructions lack semantics");
        status = reachable_stats.gap_sites.empty() ? 0 : 1;
    } else {
        const auto& stats = linear ? linear_stats : reachable_stats;
        /* A single-walk invocation is only the gate when it walks what the census claims and
         * nothing else. A production walk - one that reads the IR for roots or lifts the
         * module's pointer tables - reaches bytes that are not code, and a guess that fails
         * to decode is a guess, not a gap; `--strict` asks for the gate's answer anyway. The
         * counts are printed either way, and the gap sites are named. */
        const bool gate = !ir_dump_production && roots_path == nullptr && pointer_tables.empty();
        if (stats.failures != 0 && (gate || strict)) {
            status = 1;
        }
    }
    return status;
}
