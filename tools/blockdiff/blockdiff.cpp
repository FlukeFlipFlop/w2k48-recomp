// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Block-level differential: one guest block, two implementations, one comparison.
 *
 * The per-opcode fuzzer (tests/opcode-fuzz) settled what a single IR opcode means. This
 * asks the next question, the one PLAN.md step 5 and CLAUDE_REVIEW section 3.3 ask: does a
 * whole *block* of the game's own code compute the same thing in the recompiled C as it
 * does in dynarmic's JIT? Both sides are translations of the same lifted IR - they share
 * dynarmic's frontend - so a divergence here is the emitter or the runtime (guest.h), and
 * never the decoder.
 *
 *   - the JIT side translates the block at the captured PC with dynarmic's A32 frontend
 *     (A32::Translate), emits it with the x64 backend (A32EmitX64::Emit) and runs it
 *     (BlockOfCode::RunCode) from the captured register state;
 *   - the C side calls the block function the dispatcher would call, straight out of the
 *     runtime's own `guest_blocks` table, from the same state;
 *   - then it compares r0-r14, the CPSR bits the emitter models, the FPSCR, the extension
 *     registers, every byte either side wrote, and where the block goes next.
 *
 * One block at a time, on purpose: dynarmic's block linking and return stack buffer jump
 * straight from one block into another *inside* RunCode, which would hide the state between
 * two blocks and stop this from being a step. Both are off (UserConfig::optimizations), so
 * every block ends by returning to the host, exactly as the runtime's dispatcher does.
 *
 * The input is a snapshot from the runtime itself (`w2048-recomp --snapshot-on-spin`, or
 * `--snapshot-at`; see src/runtime/main.c). It carries the architectural state, every
 * touched memory page and the register trace of the blocks that followed it. That trace is
 * what proves the chain is faithful: if the chain's registers stop matching the run's own,
 * the tool says so and stops, because everything after that is a story about a different
 * execution.
 *
 * Usage: blockdiff <snapshot> [--blocks N] [--trace] [--one] [--quiet]
 *
 * See docs/notes/block-differential.md for the design, the capture command and the findings.
 */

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

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "guest.h"
#include "guest_blocks.h"
#include "guest_imports.h"

#include "dynarmic/backend/x64/a32_emit_x64.h"
#include "dynarmic/backend/x64/a32_jitstate.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/callback.h"
#include "dynarmic/backend/x64/jitstate_info.h"
#include "dynarmic/frontend/A32/PSR.h"
#include "dynarmic/frontend/A32/a32_location_descriptor.h"
#include "dynarmic/frontend/A32/a32_types.h"
#include "dynarmic/frontend/A32/translate/a32_translate.h"
#include "dynarmic/interface/A32/config.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/terminal.h"

namespace {

using Dynarmic::Backend::X64::A32EmitX64;
using Dynarmic::Backend::X64::A32JitState;
using Dynarmic::Backend::X64::ArgCallback;
using Dynarmic::Backend::X64::BlockOfCode;
using Dynarmic::Backend::X64::JitStateInfo;
using Dynarmic::Backend::X64::RunCodeCallbacks;
using Dynarmic::IR::Block;

const char* const kUsage =
    "usage: blockdiff <snapshot> [--blocks N] [--trace] [--one] [--quiet]\n"
    "  <snapshot>   a capture from `w2048-recomp --snapshot-on-spin|--snapshot-at`\n"
    "  --blocks N   how many blocks to chain, one at a time (default 1000)\n"
    "  --trace      print every block's result, not only the first divergence\n"
    "  --one        run only the block at the captured PC, printing it in full\n"
    "  --quiet      no per-step progress on stderr\n";

/* ------------------------------------------------------------------ the snapshot */

struct TrailEntry {
    u64 location = 0;
    u32 cpsr = 0;
    u32 fpscr = 0;
    int thumb = 0;
    u32 r[16] = {};
};

struct Snapshot {
    u32 thread_id = 0;
    std::string thread_name;
    u64 blocks_run = 0;
    u64 instructions_run = 0;
    u64 location = 0;
    u32 cpsr = 0;
    u32 fpscr = 0;
    int thumb = 0;
    int t = 0;
    int check_bit = 0;
    int halt = 0;
    u32 exclusive_tag = 0;
    u32 r[16] = {};
    u128 ext[32] = {};
    u64 trail_entries = 0;
    std::vector<TrailEntry> trail;
    std::map<u32, std::vector<u8>> pages;

    bool Load(const char* path);
};

bool Snapshot::Load(const char* path) {
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        std::fprintf(stderr, "blockdiff: cannot open %s\n", path);
        return false;
    }
    char line[8192];
    if (fgets(line, sizeof line, file) == NULL || strncmp(line, "W2048-SNAPSHOT-1", 16) != 0) {
        std::fprintf(stderr, "blockdiff: %s is not a W2048 snapshot\n", path);
        fclose(file);
        return false;
    }
    u64 page_count = 0;
    /* The header is text, one field per line, and the memory image that follows it is the
     * only binary part: the count of pages ends the header. */
    while (fgets(line, sizeof line, file) != NULL) {
        if (strncmp(line, "pages ", 6) == 0) {
            page_count = strtoull(line + 6, NULL, 10);
            break;
        }
        unsigned index = 0, value = 0;
        char text[256] = {0};
        unsigned word[4] = {0, 0, 0, 0};
        if (sscanf(line, "r %u %x", &index, &value) == 2 && index < 16) {
            r[index] = value;
        } else if (sscanf(line, "ext %u %8x%8x%8x%8x", &index, &word[0], &word[1], &word[2],
                          &word[3]) == 5 &&
                   index < 32) {
            /* The runtime writes each slot low word first; the reader rebuilds the 128-bit
             * value the same way round. */
            ext[index] = ((u128)word[3] << 96) | ((u128)word[2] << 64) | ((u128)word[1] << 32) |
                         word[0];
        } else if (sscanf(line, "thread_id %x", &thread_id) == 1) {
        } else if (sscanf(line, "thread_name %255s", text) == 1) {
            thread_name = text;
        } else if (sscanf(line, "blocks_run %" SCNu64, &blocks_run) == 1) {
        } else if (sscanf(line, "instructions_run %" SCNu64, &instructions_run) == 1) {
        } else if (sscanf(line, "location %" SCNx64, &location) == 1) {
        } else if (sscanf(line, "cpsr %x", &cpsr) == 1) {
        } else if (sscanf(line, "fpscr %x", &fpscr) == 1) {
        } else if (sscanf(line, "thumb %d", &thumb) == 1) {
        } else if (sscanf(line, "t %d", &t) == 1) {
        } else if (sscanf(line, "check_bit %d", &check_bit) == 1) {
        } else if (sscanf(line, "halt %d", &halt) == 1) {
        } else if (sscanf(line, "exclusive_tag %x", &exclusive_tag) == 1) {
        } else if (sscanf(line, "trail %" SCNu64, &trail_entries) == 1) {
        }
    }
    for (u64 i = 0; i < page_count; i++) {
        u32 address = 0;
        if (fread(&address, sizeof address, 1, file) != 1) {
            std::fprintf(stderr, "blockdiff: %s is truncated in its memory image\n", path);
            fclose(file);
            return false;
        }
        std::vector<u8> page(4096);
        if (fread(page.data(), 1, page.size(), file) != page.size()) {
            std::fprintf(stderr, "blockdiff: %s is truncated in its memory image\n", path);
            fclose(file);
            return false;
        }
        pages.emplace(address, std::move(page));
    }
    while (fgets(line, sizeof line, file) != NULL) {
        if (strncmp(line, "trail_at ", 9) != 0) {
            continue;
        }
        TrailEntry entry;
        char location_text[32] = {0};
        unsigned cpsr_value = 0, fpscr_value = 0;
        int thumb_value = 0;
        int consumed = 0;
        if (sscanf(line, "trail_at %31s %x %x %d%n", location_text, &cpsr_value, &fpscr_value,
                   &thumb_value, &consumed) != 4) {
            continue;
        }
        entry.location = strtoull(location_text, NULL, 16);
        entry.cpsr = cpsr_value;
        entry.fpscr = fpscr_value;
        entry.thumb = thumb_value;
        const char* cursor = line + consumed;
        for (int k = 0; k < 16; k++) {
            unsigned register_value = 0;
            int used = 0;
            if (sscanf(cursor, " %x%n", &register_value, &used) != 1) break;
            entry.r[k] = register_value;
            cursor += used;
        }
        trail.push_back(entry);
    }
    fclose(file);
    return true;
}

/* ------------------------------------------------------------------- guest memory */

/* The runtime's own region, rebuilt: a fresh zero-filled mapping - which is what the
 * runtime's MAP_ANONYMOUS region is for every page the run never touched - with the
 * captured pages copied in. The JIT and the C block get one mapping each, starting
 * identical, so what either writes is its own; comparing the two afterwards is the memory
 * half of the differential. Soft-dirty bits say which pages the C side wrote, so the
 * comparison looks at those pages and the ones the JIT's callbacks name, not at 4 GB. */
struct GuestMemory {
    u8* base = nullptr;
    u64 size = 0;
    std::string name;

    bool Map(const char* label) {
        name = label;
        size = (u64)GUEST_MEMORY_SIZE + GUEST_MEMORY_GUARD;
        base = (u8*)mmap(NULL, size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (base == MAP_FAILED) {
            base = nullptr;
            return false;
        }
        return true;
    }
    void Load(const Snapshot& snapshot) {
        for (const auto& entry : snapshot.pages) {
            memcpy(base + entry.first, entry.second.data(), entry.second.size());
        }
    }
    static bool ClearDirty() {
        const int fd = open("/proc/self/clear_refs", O_WRONLY);
        if (fd < 0) return false;
        const bool ok = write(fd, "4", 1) == 1;
        close(fd);
        return ok;
    }
    /* Reading /proc/self/pagemap for all 4 GB - a million entries - costs more per block
     * than the block itself, so the scan is limited to the parts of the region the run has
     * anything in: the pages of the capture, plus whatever the JIT's last block named,
     * clumped into ranges with room around them. A write outside those ranges would be a
     * write to a page the guest has never touched, which the JIT's own write set covers. */
    std::vector<std::pair<u32, u32>> scan_ranges;   /* [first page address, past the last] */

    void SetScanRanges(const Snapshot& snapshot) {
        std::vector<u32> pages;
        pages.reserve(snapshot.pages.size());
        for (const auto& entry : snapshot.pages) pages.push_back(entry.first);
        std::sort(pages.begin(), pages.end());
        const u32 slack = 256 * 1024;
        u32 range_start = 0, range_end = 0;
        for (u32 page : pages) {
            if (range_start == 0) {
                range_start = page;
                range_end = page + 4096;
                continue;
            }
            if (page <= range_end + slack) {
                range_end = page + 4096;
                continue;
            }
            scan_ranges.emplace_back(range_start > slack ? range_start - slack : 0,
                                     range_end + slack);
            range_start = page;
            range_end = page + 4096;
        }
        if (range_start != 0) {
            scan_ranges.emplace_back(range_start > slack ? range_start - slack : 0,
                                     range_end + slack);
        }
    }

    /* Every page whose soft-dirty bit is set in the ranges above: the pages written since
     * the last ClearDirty(). Bit 55 of a pagemap entry is the soft-dirty bit. */
    std::vector<u32> DirtyPages() const {
        std::vector<u32> dirty;
        const int fd = open("/proc/self/pagemap", O_RDONLY);
        if (fd < 0) return dirty;
        const u64 base_first = (u64)(uintptr_t)base / 4096;
        std::vector<u64> entries(1024);
        for (const auto& range : scan_ranges) {
            const u64 first = (u64)range.first / 4096 - base_first;
            const u64 count = (range.second - range.first) / 4096;
            for (u64 at = 0; at < count; at += entries.size()) {
                const u64 n = std::min<u64>(entries.size(), count - at);
                const ssize_t got =
                    pread(fd, entries.data(), (size_t)n * 8, (off_t)((base_first + first + at) * 8));
                if (got <= 0) break;
                for (u64 i = 0; i < (u64)got / 8; i++) {
                    if (entries[i] & (1ull << 55)) {
                        dirty.push_back((u32)((first + at + i) * 4096));
                    }
                }
            }
        }
        close(fd);
        return dirty;
    }
};

/* --------------------------------------------------------------------- JIT fixture */

struct Callbacks final : public Dynarmic::A32::UserCallbacks {
    GuestMemory* memory = nullptr;
    std::vector<u32>* written_pages = nullptr;
    u32 exclusive_tag = 0;

    void Reset() {
        exclusive_tag = 0;
        written_pages->clear();
    }
    std::optional<std::uint32_t> MemoryReadCode(Dynarmic::A32::VAddr vaddr) override {
        return (std::uint32_t)Read(vaddr, 4);
    }
    bool PreCodeReadHook(bool, Dynarmic::A32::VAddr, Dynarmic::A32::IREmitter&) override {
        return true;
    }
    void PreCodeTranslationHook(bool, Dynarmic::A32::VAddr, Dynarmic::A32::IREmitter&) override {}

    std::uint8_t MemoryRead8(Dynarmic::A32::VAddr vaddr) override {
        return (std::uint8_t)Read(vaddr, 1);
    }
    std::uint16_t MemoryRead16(Dynarmic::A32::VAddr vaddr) override {
        return (std::uint16_t)Read(vaddr, 2);
    }
    std::uint32_t MemoryRead32(Dynarmic::A32::VAddr vaddr) override {
        return (std::uint32_t)Read(vaddr, 4);
    }
    std::uint64_t MemoryRead64(Dynarmic::A32::VAddr vaddr) override { return Read(vaddr, 8); }

    void MemoryWrite8(Dynarmic::A32::VAddr vaddr, std::uint8_t value) override {
        Write(vaddr, value, 1);
    }
    void MemoryWrite16(Dynarmic::A32::VAddr vaddr, std::uint16_t value) override {
        Write(vaddr, value, 2);
    }
    void MemoryWrite32(Dynarmic::A32::VAddr vaddr, std::uint32_t value) override {
        Write(vaddr, value, 4);
    }
    void MemoryWrite64(Dynarmic::A32::VAddr vaddr, std::uint64_t value) override {
        Write(vaddr, value, 8);
    }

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
    u64 Read(u32 vaddr, unsigned width) const {
        u64 value = 0;
        if ((u64)vaddr + width <= memory->size) {
            memcpy(&value, memory->base + vaddr, width);
        }
        return value;
    }
    void Write(u32 vaddr, u64 value, unsigned width) {
        if ((u64)vaddr + width <= memory->size) {
            memcpy(memory->base + vaddr, &value, width);
        }
        written_pages->push_back(vaddr & ~0xFFFu);
    }
    bool ExclusiveWrite(u32 vaddr, u64 value, u64 expected, unsigned width) {
        const bool matched = exclusive_tag == vaddr + 1 && Read(vaddr, width) == expected;
        if (matched) Write(vaddr, value, width);
        exclusive_tag = 0;
        return matched;
    }
};

const void* g_force_return = nullptr;
const void* LookupForceReturn(void*) { return g_force_return; }

/* Which extension registers a block touches, and in which class.
 *
 * This is not a detail: dynarmic's register file is the architecture's - 256 bytes indexed
 * by double register, so D_k is at byte 8k, S_k at 4k and Q_k at 16k, which is why S2 and
 * D1 *are* the same bytes - while guest.h keeps one 128-bit slot per register *number*, so
 * D_k is in slot k and S_k is in slot k as well. The two agree inside a class and disagree
 * across classes, so the block decides which view of the state can be seeded faithfully:
 * seeding all three at once would have each overwrite the other. */
struct ExtUse {
    bool single[32] = {};
    bool dword[32] = {};
    bool quad[16] = {};
    int classes = 0;
};

ExtUse ExtRegistersOf(const Block& block) {
    ExtUse use;
    bool have_single = false, have_dword = false, have_quad = false;
    for (const auto& instruction : block.Instructions()) {
        for (size_t i = 0; i < instruction.NumArgs(); i++) {
            const Dynarmic::IR::Value argument = instruction.GetArg(i);
            if (argument.GetType() != Dynarmic::IR::Type::A32ExtReg) continue;
            const u32 number = (u32)argument.GetA32ExtRegRef();
            if (number < 32) {
                use.single[number] = true;
                have_single = true;
            } else if (number < 64) {
                use.dword[number - 32] = true;
                have_dword = true;
            } else {
                use.quad[number - 64] = true;
                have_quad = true;
            }
        }
    }
    use.classes = (int)have_single + (int)have_dword + (int)have_quad;
    return use;
}

void SeedExtRegisters(A32JitState& state, const GuestCtx& ctx, const ExtUse& use) {
    u8* base = (u8*)state.ExtReg.data();
    if (use.classes == 0) return;
    for (u32 k = 0; k < 32; k++) {
        if (use.single[k]) {
            const u32 value = (u32)ctx.ext[k];
            memcpy(base + k * 4, &value, 4);
        }
        if (use.dword[k]) {
            const u64 value = (u64)ctx.ext[k];
            memcpy(base + k * 8, &value, 8);
        }
    }
    for (u32 k = 0; k < 16; k++) {
        if (use.quad[k]) {
            u128 value = ctx.ext[k];
            memcpy(base + k * 16, &value, 16);
        }
    }
}

struct Jit {
    GuestMemory* memory = nullptr;
    Callbacks callbacks;
    std::vector<u32> written_pages;
    Dynarmic::ExclusiveMonitor monitor{1};
    Dynarmic::A32::UserConfig conf;
    A32JitState state;
    std::optional<BlockOfCode> code;
    std::optional<A32EmitX64> emitter;
    std::map<u64, Block> translated;              /* the IR, per location: a loop revisits */
    std::map<u64, Dynarmic::Backend::X64::CodePtr> entrypoints;  /* and so does the emitter */
    std::map<u64, ExtUse> uses;                    /* which ext registers each block touches */

    explicit Jit(GuestMemory* memory_) : memory(memory_) {
        callbacks.memory = memory_;
        callbacks.written_pages = &written_pages;
        conf.callbacks = &callbacks;
        conf.global_monitor = &monitor;
        conf.processor_id = 0;
        conf.enable_cycle_counting = false;
        /* One block per RunCode: both of these let a block jump into another one without
         * coming back here, which would hide the state in between - and the runtime's
         * dispatcher is exactly a "come back here" per block. */
        conf.optimizations = Dynarmic::all_safe_optimizations &
                             ~(Dynarmic::OptimizationFlag::BlockLinking |
                               Dynarmic::OptimizationFlag::ReturnStackBuffer);
        code.emplace(RunCodeCallbacks{std::make_unique<ArgCallback>(LookupForceReturn, 0),
                                      std::make_unique<ArgCallback>(+[](Callbacks*) {}, 0),
                                      std::make_unique<ArgCallback>(
                                          +[](Callbacks*) -> u64 { return 1000; }, 0),
                                      false},
                     JitStateInfo{state}, 256u * 1024 * 1024, [](BlockOfCode&) {});
        g_force_return = code->GetForceReturnFromRunCodeAddress();
        emitter.emplace(*code, conf, nullptr);
    }

    /* The same state the C side is about to run from: the differential is only meaningful
     * if neither side has anything the other does not.
     *
     * The upper location descriptor is part of that state: it is where the JIT keeps the
     * Thumb flag and the IT state of the location a block is *running at* (the runtime keeps
     * the Thumb flag in ctx.t and the IT bits in its own location), and dynarmic's block
     * entry - its dispatcher - is what sets it. Seed it from the location being run, or a
     * block whose terminal does not rewrite it (an `If`, whose two targets are branched to
     * statically) sees a stale zero and the tool reports a Thumb bit that differs when
     * nothing does. */
    void Seed(const GuestCtx& ctx, const ExtUse& use, u64 location) {
        state = A32JitState{};
        for (int i = 0; i < 16; i++) state.Reg[i] = ctx.r[i];
        state.SetCpsr(ctx.cpsr);
        state.SetFpscr(ctx.fpscr);
        state.upper_location_descriptor = (u32)((location >> 32) & 0xFFFFu);
        SeedExtRegisters(state, ctx, use);
        callbacks.exclusive_tag = ctx.exclusive_tag;
    }

    Dynarmic::Backend::X64::CodePtr Prepare(u64 location, const GuestCtx& ctx) {
        const auto known = entrypoints.find(location);
        if (known != entrypoints.end()) return known->second;
        auto block = translated.find(location);
        if (block == translated.end()) {
            const u32 pc = (u32)(location & 0xFFFFFFFFu);
            Dynarmic::A32::PSR psr{ctx.cpsr};
            psr.T(((location >> 32) & 1) != 0);
            /* The FPSCR is part of a block's identity: it decides how the block's floating
             * point is emitted. The guest's own value is what both sides must use. */
            const Dynarmic::A32::LocationDescriptor descriptor{pc, psr,
                                                              Dynarmic::A32::FPSCR{ctx.fpscr}};
            block = translated
                        .emplace(location, Dynarmic::A32::Translate(
                                               descriptor, &callbacks,
                                               Dynarmic::A32::TranslationOptions{}))
                        .first;
        }
        const auto prepared = emitter->Emit(block->second);
        entrypoints.emplace(location, prepared.entrypoint);
        uses.emplace(location, ExtRegistersOf(block->second));
        return prepared.entrypoint;
    }
};

/* ------------------------------------------------------------------- the C fixture */

struct CResult {
    u64 next = 0;
    bool faulted = false;
    std::string fault;
};

GuestBlockFn BlockAt(u64 location) {
    u32 low = 0, high = guest_blocks.count;
    while (low < high) {
        const u32 middle = low + (high - low) / 2;
        const u64 candidate = guest_blocks.entries[middle].loc;
        if (candidate == location) return guest_blocks.entries[middle].run;
        if (candidate < location) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return nullptr;
}

const char* BlockNameAt(u64 location) {
    u32 low = 0, high = guest_blocks.count;
    while (low < high) {
        const u32 middle = low + (high - low) / 2;
        const u64 candidate = guest_blocks.entries[middle].loc;
        if (candidate == location) return guest_blocks.entries[middle].function;
        if (candidate < location) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return nullptr;
}

const GuestImport* ImportAt(u32 address) {
    for (size_t i = 0; i < sizeof guest_imports / sizeof guest_imports[0]; i++) {
        if (guest_imports[i].address == address) return &guest_imports[i];
    }
    return nullptr;
}

/* ----------------------------------------------------------------------- comparison */

/* The CPSR bits compared: the flags the emitter's generated C models, the Q and GE bits,
 * the IT state (which decides how the following instructions execute) and the mode.
 *
 * The Thumb bit is deliberately not here. dynarmic's CPSR is composed from the location
 * descriptor the JIT is about to run - a block that ends in a branch to ARM code leaves the
 * JIT's T bit clear - while the runtime keeps "the mode the guest set" in ctx.cpsr and
 * ctx.t and carries the target's mode in the location the block *returns* (which is how its
 * dispatcher picks the next block, and how it makes the same jump). The mode is compared
 * where it is authoritative, in the next location, not twice in two representations of it. */
constexpr u32 kCpsrMask = CPSR_NZCV | CPSR_Q | (0xFu << CPSR_GE_SHIFT) | (0xFCu << 8) | 0x1Fu;

/* The FPSCR bits the runtime models. The cumulative exception flags (IOC/DZC/OFC/UFC/IXC,
 * and QC) are modelled by neither side - see docs/notes/opcode-fixes.md - so they are excluded
 * here and reported separately, rather than as a divergence of the block. */
constexpr u32 kFpscrMask = 0xFFF70000u;

struct Divergence {
    bool found = false;
    std::string what;
    std::string expected;
    std::string actual;
};

std::string Hex(u64 value, int digits) {
    char text[32];
    snprintf(text, sizeof text, "0x%0*" PRIx64, digits, value);
    return text;
}

std::string Hex128(u128 value) {
    char text[48];
    snprintf(text, sizeof text, "0x%016" PRIx64 "%016" PRIx64, (u64)(value >> 64), (u64)value);
    return text;
}

/* dynarmic lays its extension registers out architecturally - S_k at byte 4k, D_k at 8k,
 * Q_k at 16k inside ExtReg - while guest.h keeps one 128-bit slot per register number, so
 * the two views agree only read through the same class. */
u128 JitExtView(const A32JitState& state, unsigned width, u32 index) {
    const size_t offset = (size_t)width * index;
    if (offset + width > sizeof state.ExtReg) return 0;
    u128 value = 0;
    memcpy(&value, (const u8*)state.ExtReg.data() + offset, width);
    return value;
}

/* Where each side says the block goes next. The C side: the runtime's dispatcher rule, a
 * block returning 0 meaning "read the PC". The JIT side: dynarmic leaves the target PC in
 * Reg[15] and the rest of the location - the Thumb bit, above all - in the upper location
 * descriptor. */
u64 NextLocationC(const CResult& result, const GuestCtx& ctx) {
    if (result.next != 0) return result.next;
    return (u64)ctx.r[15] | ((u64)ctx.t << 32);
}

u64 NextLocationJit(const A32JitState& state) {
    return (u64)state.Reg[15] | ((u64)(state.upper_location_descriptor & 1u) << 32) |
           ((u64)((state.upper_location_descriptor >> 8) & 0xFFu) << 40);
}

void CompareState(const GuestCtx& ctx, const A32JitState& state, const ExtUse& use,
                  Divergence& divergence) {
    /* r15 is deliberately not compared: on a branch dynarmic's emitted code writes the
     * target PC into its Reg[15] while the generated C only *returns* the location and
     * leaves r15 as the guest left it. That difference is not guest-visible - the runtime's
     * dispatcher uses the returned location, and so does the chain - and the real question,
     * where control flow goes, is compared directly below. */
    for (int i = 0; i < 15; i++) {
        if (ctx.r[i] != state.Reg[i]) {
            divergence.found = true;
            divergence.what = "r" + std::to_string(i);
            divergence.expected = Hex(state.Reg[i], 8) + " (JIT)";
            divergence.actual = Hex(ctx.r[i], 8) + " (C)";
            return;
        }
    }
    const u32 cpsr_jit = state.Cpsr();
    if ((ctx.cpsr & kCpsrMask) != (cpsr_jit & kCpsrMask)) {
        divergence.found = true;
        divergence.what = "cpsr";
        divergence.expected = Hex(cpsr_jit & kCpsrMask, 8) + " (JIT)";
        divergence.actual = Hex(ctx.cpsr & kCpsrMask, 8) + " (C)";
        return;
    }
    const u32 fpscr_jit = state.Fpscr();
    if ((ctx.fpscr & kFpscrMask) != (fpscr_jit & kFpscrMask)) {
        divergence.found = true;
        divergence.what = "fpscr";
        divergence.expected = Hex(fpscr_jit & kFpscrMask, 8) + " (JIT)";
        divergence.actual = Hex(ctx.fpscr & kFpscrMask, 8) + " (C)";
        return;
    }
    for (u32 index = 0; index < 32; index++) {
        const u128 slot = ctx.ext[index];
        const u128 single = (u32)slot;
        const u128 dword = (u64)slot;
        const bool used = use.single[index] || use.dword[index] ||
                          (index < 16 && use.quad[index]);
        if (!used) {
            /* The block never names this register in any class, so neither side can have
             * changed it and the two representations cannot be compared: dynarmic aliases
             * S/D/Q architecturally while the runtime keeps one slot per number. */
            continue;
        }
        if (JitExtView(state, 4, index) != single) {
            divergence.found = true;
            divergence.what = "s" + std::to_string(index);
            divergence.expected = Hex128(JitExtView(state, 4, index)) + " (JIT)";
            divergence.actual = Hex128(single) + " (C)";
            return;
        }
        if (JitExtView(state, 8, index) != dword) {
            divergence.found = true;
            divergence.what = "d" + std::to_string(index);
            divergence.expected = Hex128(JitExtView(state, 8, index)) + " (JIT)";
            divergence.actual = Hex128(dword) + " (C)";
            return;
        }
        if (JitExtView(state, 16, index) != slot) {
            divergence.found = true;
            divergence.what = "q" + std::to_string(index);
            divergence.expected = Hex128(JitExtView(state, 16, index)) + " (JIT)";
            divergence.actual = Hex128(slot) + " (C)";
            return;
        }
    }
}

struct MemoryDiff {
    bool different = false;
    u32 address = 0;
    u8 expected = 0;
    u8 actual = 0;
    u64 bytes = 0;
    u64 pages = 0;
};

/* Both sides wrote into their own copy of the captured memory; a byte that differs is a
 * byte the two implementations disagree about. Only the pages either side touched can
 * differ, so those are the pages compared. */
MemoryDiff CompareMemory(const GuestMemory& jit_memory, const GuestMemory& c_memory,
                         const std::vector<u32>& jit_pages, const std::vector<u32>& c_pages) {
    MemoryDiff diff;
    std::vector<u32> pages = jit_pages;
    pages.insert(pages.end(), c_pages.begin(), c_pages.end());
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    for (u32 page : pages) {
        const u8* expected = jit_memory.base + page;
        const u8* actual = c_memory.base + page;
        for (u32 i = 0; i < 4096; i++) {
            if (expected[i] != actual[i]) {
                diff.bytes++;
                if (!diff.different) {
                    diff.different = true;
                    diff.address = page + i;
                    diff.expected = expected[i];
                    diff.actual = actual[i];
                }
            }
        }
        if (diff.different) diff.pages++;
    }
    return diff;
}

/* ------------------------------------------------------------------------- the chain */

struct Options {
    const char* snapshot = nullptr;
    u64 blocks = 1000;
    bool trace = false;
    bool one = false;
    bool quiet = false;
};
}  // namespace

int main(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; i++) {
        const std::string argument = argv[i];
        if (argument == "--blocks" && i + 1 < argc) {
            options.blocks = strtoull(argv[++i], NULL, 10);
        } else if (argument == "--trace") {
            options.trace = true;
        } else if (argument == "--one") {
            options.one = true;
        } else if (argument == "--quiet") {
            options.quiet = true;
        } else if (argument == "--help" || argument == "-h") {
            std::fputs(kUsage, stdout);
            return 0;
        } else if (!argument.empty() && argument[0] == '-') {
            std::fprintf(stderr, "blockdiff: unknown option %s\n%s", argv[i], kUsage);
            return 2;
        } else {
            options.snapshot = argv[i];
        }
    }
    if (options.snapshot == nullptr) {
        std::fputs(kUsage, stderr);
        return 2;
    }

    Snapshot snapshot;
    if (!snapshot.Load(options.snapshot)) return 1;

    GuestMemory jit_memory, c_memory;
    if (!jit_memory.Map("jit") || !c_memory.Map("c")) {
        std::fprintf(stderr, "blockdiff: cannot map the guest region\n");
        return 1;
    }
    jit_memory.Load(snapshot);
    c_memory.Load(snapshot);
    c_memory.SetScanRanges(snapshot);

    std::printf("snapshot   : %s\n", options.snapshot);
    std::printf("captured   : thread %s (0x%08x), block %llu, at 0x%08x%s, %zu memory pages\n",
                snapshot.thread_name.c_str(), snapshot.thread_id,
                (unsigned long long)snapshot.blocks_run, (u32)snapshot.location,
                ((snapshot.location >> 32) & 1) ? " (thumb)" : " (arm)", snapshot.pages.size());
    std::printf("registers  : r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x\n", snapshot.r[0],
                snapshot.r[1], snapshot.r[2], snapshot.r[3]);
    std::printf("             r8=0x%08x r9=0x%08x r10=0x%08x r11=0x%08x\n", snapshot.r[8],
                snapshot.r[9], snapshot.r[10], snapshot.r[11]);
    std::printf("             sp=0x%08x lr=0x%08x pc=0x%08x cpsr=0x%08x fpscr=0x%08x\n",
                snapshot.r[13], snapshot.r[14], snapshot.r[15], snapshot.cpsr, snapshot.fpscr);
    std::printf("trail      : %zu block states recorded after the capture\n\n",
                snapshot.trail.size());

    Jit jit(&jit_memory);

    GuestCtx ctx{};
    ctx.mem = c_memory.base;
    for (int i = 0; i < 16; i++) ctx.r[i] = snapshot.r[i];
    ctx.cpsr = snapshot.cpsr;
    ctx.fpscr = snapshot.fpscr;
    ctx.t = (u8)snapshot.t;
    ctx.check_bit = (u8)snapshot.check_bit;
    ctx.halt = (u8)snapshot.halt;
    ctx.exclusive_tag = snapshot.exclusive_tag;
    for (int i = 0; i < 32; i++) ctx.ext[i] = snapshot.ext[i];

    u64 location = snapshot.location;
    u64 matched = 0;
    u64 diverged = 0;
    std::string stop_reason = "the block budget ran out";
    bool trail_checked = true;
    size_t trail_verified = 0;
    bool r15_artifact_seen = false;

    for (u64 step = 0; step < options.blocks; step++) {
        const u32 pc = (u32)(location & 0xFFFFFFFFu);
        const int thumb = (int)((location >> 32) & 1u);
        const char* const function = BlockNameAt(location);
        GuestBlockFn c_block = BlockAt(location);
        /* The state the block is entered with, kept for the report: by the time a
         * divergence is printed, ctx holds what the block *did*. */
        u32 entering[16];
        for (int i = 0; i < 16; i++) entering[i] = ctx.r[i];
        const u32 entering_cpsr = ctx.cpsr;
        const u32 entering_fpscr = ctx.fpscr;
        const int entering_t = ctx.t;

        /* The chain is only describing the run while its state is still the run's own. */
        if (step > 0 && step - 1 < snapshot.trail.size()) {
            const TrailEntry& expected = snapshot.trail[step - 1];
            bool same_location = ((expected.location & 0xFFFFFFFFu) == pc) &&
                                 (int)((expected.location >> 32) & 1u) == thumb;
            bool same_registers = true;
            for (int i = 0; i < 16 && same_registers; i++) {
                if (expected.r[i] != ctx.r[i]) same_registers = false;
            }
            const bool same_cpsr = (expected.cpsr & kCpsrMask) == (ctx.cpsr & kCpsrMask);
            if (!same_location || !same_registers || !same_cpsr) {
                std::fprintf(stderr,
                             "blockdiff: at step %llu the chain is at 0x%08x but the run was at "
                             "0x%08x entering this block; the chain is no longer the run\n",
                             (unsigned long long)step, pc, (u32)expected.location);
                for (int i = 0; i < 16; i++) {
                    if (expected.r[i] != ctx.r[i]) {
                        std::fprintf(stderr, "  r%-2d run 0x%08x  chain 0x%08x\n", i,
                                     expected.r[i], ctx.r[i]);
                    }
                }
                stop_reason = "the chain left the run's own trace";
                trail_checked = false;
                break;
            }
            trail_verified++;
        }

        if (c_block == nullptr) {
            char text[128];
            snprintf(text, sizeof text, "there is no lifted block at 0x%08x%s", pc,
                     thumb ? " (thumb)" : " (arm)");
            stop_reason = text;
            break;
        }
        const GuestImport* import = ImportAt(pc);
        if (import != nullptr) {
            char text[512];
            snprintf(text, sizeof text,
                     "0x%08x is the import stub %s::%s: the dispatcher answers it with the HLE "
                     "layer while the JIT would run the image's own stub, so there is nothing "
                     "to compare",
                     pc, import->library, import->name);
            stop_reason = text;
            break;
        }

        /* --- the JIT side ------------------------------------------------------------ */
        const Dynarmic::Backend::X64::CodePtr entrypoint = jit.Prepare(location, ctx);
        const ExtUse& use = jit.uses.at(location);
        jit.Seed(ctx, use, location);
        jit.callbacks.Reset();
        jit.code->RunCode(&jit.state, entrypoint);
        const std::vector<u32> jit_pages = jit.written_pages;

        /* --- the C side --------------------------------------------------------------- */
        if (!GuestMemory::ClearDirty()) {
            std::fprintf(stderr, "blockdiff: /proc/self/clear_refs is unusable, so what the C "
                                 "block writes cannot be seen\n");
            return 1;
        }
        ctx.faulted = 0;
        ctx.blocks_run++;
        CResult c_result;
        c_result.next = c_block(&ctx);
        c_result.faulted = ctx.faulted != 0;
        if (c_result.faulted) c_result.fault = ctx.fault;
        const std::vector<u32> c_pages = c_memory.DirtyPages();

        /* --- the comparison ----------------------------------------------------------- */
        Divergence divergence;
        CompareState(ctx, jit.state, use, divergence);
        MemoryDiff memory_diff;
        if (!divergence.found) {
            memory_diff = CompareMemory(jit_memory, c_memory, jit_pages, c_pages);
            if (memory_diff.different) {
                divergence.found = true;
                divergence.what = "memory at " + Hex(memory_diff.address, 8);
                divergence.expected = Hex(memory_diff.expected, 2) + " (JIT)";
                divergence.actual = Hex(memory_diff.actual, 2) + " (C)";
            }
        }
        if (!divergence.found && c_result.faulted) {
            divergence.found = true;
            divergence.what = "the C block faulted";
            divergence.expected = "no fault";
            divergence.actual = c_result.fault;
        }
        const u64 c_next = NextLocationC(c_result, ctx);
        const u64 jit_next = NextLocationJit(jit.state);
        if (!divergence.found && (((c_next ^ jit_next) & 0x1FFFFFFFFull) != 0)) {
            divergence.found = true;
            divergence.what = "where the block goes next";
            divergence.expected = Hex(jit_next, 17) + " (JIT)";
            divergence.actual = Hex(c_next, 17) + " (C)";
        }
        if (!divergence.found && ctx.r[15] != jit.state.Reg[15] && (u32)c_next != ctx.r[15]) {
            /* Not a divergence as explained at CompareState, but worth saying once. */
            r15_artifact_seen = true;
        }

        if (divergence.found) {
            diverged++;
            std::printf("\n=== the first divergence: step %llu, block 0x%08x%s  (%s)\n",
                        (unsigned long long)step, pc, thumb ? " (thumb)" : " (arm)",
                        function ? function : "?");
            std::printf("  %s\n", divergence.what.c_str());
            std::printf("    expected (dynarmic's JIT): %s\n", divergence.expected.c_str());
            std::printf("    actual   (the compiled C): %s\n", divergence.actual.c_str());
            std::printf("  the state entering the block:\n");
            for (int i = 0; i < 16; i += 4) {
                std::printf("   ");
                for (int k = 0; k < 4; k++) {
                    std::printf(" r%-2d 0x%08x", i + k, entering[i + k]);
                }
                std::printf("\n");
            }
            std::printf("   cpsr 0x%08x fpscr 0x%08x t=%d\n", entering_cpsr, entering_fpscr,
                        entering_t);
            std::printf("  the block's IR (as dynarmic translated it):\n");
            const auto block = jit.translated.find(location);
            if (block != jit.translated.end()) {
                std::printf("%s", Dynarmic::IR::DumpBlock(block->second).c_str());
            }
            std::printf("  memory: the JIT wrote %zu pages, the C side dirtied %zu pages, "
                        "%llu bytes differ\n",
                        jit_pages.size(), c_pages.size(),
                        (unsigned long long)memory_diff.bytes);
            break;
        }

        matched++;
        if (options.trace) {
            std::printf("  step %4llu  0x%08x%s %-24s r0=0x%08x r1=0x%08x r10=0x%08x "
                        "next=0x%08x\n",
                        (unsigned long long)step, pc, thumb ? "/t" : "/a",
                        function ? function : "?", ctx.r[0], ctx.r[1], ctx.r[10],
                        (u32)(c_next & 0xFFFFFFFFu));
        } else if (!options.quiet && step % 250 == 249) {
            std::fprintf(stderr, "blockdiff: %llu blocks matched, at 0x%08x\n",
                         (unsigned long long)matched, pc);
        }
        if (options.one) {
            stop_reason = "--one asked for a single block";
            break;
        }
        location = c_next;
    }

    std::printf("\n");
    std::printf("blocks compared   : %llu matched, %llu diverged\n", (unsigned long long)matched,
                (unsigned long long)diverged);
    std::printf("run trace checked : %zu of %zu captured block states\n", trail_verified,
                snapshot.trail.size());
    if (trail_checked && trail_verified > 0) {
        std::printf("                    every one matched the chain, so the chain is the run\n");
    }
    if (r15_artifact_seen) {
        std::printf("r15               : differs on branch blocks, and only because dynarmic's "
                    "JIT writes the branch target into its own Reg[15] while the generated C "
                    "returns the location instead of storing it (see CompareState)\n");
    }
    std::printf("stopped           : %s\n", stop_reason.c_str());
    if (diverged == 0) {
        std::printf("verdict           : every block matched dynarmic's JIT\n");
    }
    return diverged == 0 ? 0 : 1;
}
