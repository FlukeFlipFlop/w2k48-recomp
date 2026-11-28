// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// The x64 backend reaches for a disassembler in two places: the debug dump on a fastmem
// fault, and A32::Jit's own disassembler entry points. Both need Zydis, which is a whole
// extra C library to build, and the fuzzer never calls either. This file replaces
// common/x64_disassemble.cpp (see build.sh) so the harness links without Zydis.
#include "dynarmic/common/x64_disassemble.h"

namespace Dynarmic::Common {

std::string DisassembleX64(const void*, const void*) {
    return {};
}

void DumpDisassembledX64(const void*, size_t) {}

}  // namespace Dynarmic::Common
