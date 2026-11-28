#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

# Syntax-probe Vita3K renderer translation units against the port's include path, to map how big
# the shim has to be. Usage: probe.sh <source.cpp> [more.cpp ...]
cd "$(dirname "$0")/../.." || exit 1
V=Vita3K
INC="-Isrc/renderer/shim/include -I$V/build/linux-ninja-clang/vita3k/config \
-I$V/vita3k/renderer/include -I$V/vita3k/display/include -I$V/vita3k/emuenv/include \
-I$V/vita3k/mem/include -I$V/vita3k/util/include -I$V/external/fmt/include \
-I$V/external/spdlog/include -I$V/vita3k/kernel/include -I$V/vita3k/rtc/include \
-I$V/vita3k/cpu/include -I$V/vita3k/nids/include -I$V/external/stb -I$V/vita3k/shader/include \
-I$V/vita3k/features/include -I$V/vita3k/gxm/include -I$V/vita3k/glutil/include \
-I$V/external/glad/include -I$V/vita3k/threads/include -I$V/vita3k/config/include \
-I$V/vita3k/input/include -I$V/vita3k/vkutil/include \
-I$V/external/VulkanMemoryAllocator-Hpp/Vulkan-Headers/include \
-I$V/external/VulkanMemoryAllocator-Hpp/include \
-I$V/external/VulkanMemoryAllocator-Hpp/VulkanMemoryAllocator/include \
-I$V/vita3k/overlay/include -I$V/vita3k/app/include -I$V/vita3k/dialog/include \
-I$V/vita3k/lang/include -I$V/vita3k/io/include -I$V/vita3k/np/include -I$V/external/ddspp \
-I$V/build/linux-ninja-clang/external/sdl/include-revision -I$V/external/sdl/include \
-I$V/external/ffmpeg/include -I$V/external/xxHash/cmake_unofficial/.. \
-I$V/external/concurrentqueue -I$V/vita3k/module/include -I$V/vita3k/motion/include \
-I$V/vita3k/touch/include -I$V/vita3k/ctrl/include -I$V/vita3k/patch/include \
-I$V/vita3k/threads/include -I$V/vita3k/rtc/include -I$V/vita3k/nids/include"
DEF="-DBOOST_ATOMIC_NO_LIB -DBOOST_FILESYSTEM_NO_LIB -DSPDLOG_COMPILED_LIB -DSPDLOG_FMT_EXTERNAL \
-DSPDLOG_NO_THREAD_ID -D__cpp_lib_expected=202211L -DPORT_NO_GL=1"
rc=0
for src in "$@"; do
    echo "=== $src"
    clang++ -std=c++23 -O0 -w -fsyntax-only $DEF $INC "$src" 2>&1 | head -8
done
