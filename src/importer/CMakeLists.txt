# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

# w2k48-import: reads the user's PCSA00015 dump (zips, a Vita3K data directory, or eboot.elf + data/) and writes
# build/game/eboot.elf. It is built from a handful of Vita3K sources only (not the emulator): miniz, packages/sce_utils.cpp
# (the SELF check), libfat16 (linked by sce_utils), util/string_utils.cpp. fmt and spdlog are used header-only.
#   cmake -S src/importer -B build/import -DVITA3K_DIR=$PWD/third_party/Vita3K && cmake --build build/import
cmake_minimum_required(VERSION 3.20)
project(w2k48_import CXX C)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(VITA3K_DIR "" CACHE PATH "the third_party/Vita3K checkout (read only; nothing is written there)")
if(NOT EXISTS "${VITA3K_DIR}/vita3k/packages/src/sce_utils.cpp")
  message(FATAL_ERROR "VITA3K_DIR=${VITA3K_DIR} is not a Vita3K checkout (git submodule update --init --recursive --depth 1)")
endif()
find_package(OpenSSL REQUIRED)
set(V3K ${VITA3K_DIR})
add_executable(w2k48-import
  main.cpp
  ${V3K}/vita3k/packages/src/sce_utils.cpp
  ${V3K}/vita3k/util/src/string_utils.cpp
  ${V3K}/external/libfat16/src/fat16.cpp
  ${V3K}/external/miniz/miniz.c)
target_include_directories(w2k48-import SYSTEM PRIVATE
  ${V3K}/vita3k/packages/include ${V3K}/vita3k/util/include ${V3K}/external/miniz
  ${V3K}/external/libfat16/include ${V3K}/external/vita-toolchain/src
  ${V3K}/external/fmt/include ${V3K}/external/spdlog/include ${V3K}/external/boost)
target_compile_definitions(w2k48-import PRIVATE SPDLOG_FMT_EXTERNAL FMT_HEADER_ONLY SPDLOG_HEADER_ONLY)
target_link_libraries(w2k48-import PRIVATE OpenSSL::Crypto)
# Vita3K's own sources compile with warnings (deprecated wstring_convert ...) that are not ours to fix: silence them.
set_source_files_properties(
  ${V3K}/vita3k/packages/src/sce_utils.cpp ${V3K}/vita3k/util/src/string_utils.cpp
  ${V3K}/external/libfat16/src/fat16.cpp ${V3K}/external/miniz/miniz.c PROPERTIES COMPILE_OPTIONS -w)
