# The renderer port (PLAN step 7 / CLAUDE_REVIEW §6, serial steps 1-2).
#
# What this builds
# ----------------
#   renderer_port   static library: Vita3K's renderer compiled *from its own sources* (nothing is
#                   copied; the tree it reads carries this project's patches, see
#                   src/renderer/patches/series, and docs/notes/renderer-port.md),
#                   plus the support modules it links against (mem, util,
#                   vkutil, glutil, gxm). Only the emulator pieces the renderer does not need are
#                   replaced, and they are replaced at *link* level (see src/shim_emulator.cpp),
#                   not by shadowing headers - so the port compiles against the same headers
#                   Vita3K compiles against, and their semantics cannot drift.
#   replay          the replay tool: maps the flat 4 GiB guest region, loads a capture file
#                   (guest memory blocks + the renderer command stream), and feeds it to the
#                   ported renderer.
#
# Why it is a separate build
# --------------------------
# The runtime (`src/runtime`) is C and owns the flat guest memory model; this is C++23 and
# owns the Vulkan side. Keeping them in separate builds means neither has to grow the other's
# assumptions, and `make` in the repo root is unaffected by renderer work.
#
# Third-party libraries are taken from Vita3K's own build tree (external/*/Release/*.a) instead of
# rebuilding fmt/spdlog/glslang/... from scratch; they are built in VITA3K_BUILD_DIR
# (by default build/vita3k; `make` passes -DVITA3K_DIR / -DVITA3K_BUILD_DIR),
# documented in docs/notes/renderer-port.md. The port's own sources are always compiled here.
#
# Build (clang++, as Vita3K itself is built):
#   cmake -S src/renderer -B build/renderer -G Ninja
#   cmake --build build/renderer -j2

cmake_minimum_required(VERSION 3.22)

# Vita3K is built with clang++ and this tree's C++23 sources use facilities (std::ranges::to)
# that GCC 13's libstdc++ does not have yet, so the port uses the same compiler rather than
# working around it.
if(NOT DEFINED CMAKE_CXX_COMPILER)
    set(CMAKE_CXX_COMPILER clang++)
endif()

project(renderer_port CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# Where the emulator's sources and its prebuilt externals live. Overridable so this can be
# pointed at another checkout: -DVITA3K_DIR=/path/to/Vita3K
set(VITA3K_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/Vita3K" CACHE PATH "Vita3K source tree")
get_filename_component(VITA3K_DIR "${VITA3K_DIR}" ABSOLUTE)
set(VITA3K_BUILD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../build/vita3k" CACHE PATH "Vita3K build tree (externals)")
set(VITA3K_LIBS "${VITA3K_BUILD_DIR}/external" CACHE PATH "Prebuilt third-party libraries")

if(NOT EXISTS "${VITA3K_DIR}/vita3k/renderer/src/renderer.cpp")
    message(FATAL_ERROR "VITA3K_DIR=${VITA3K_DIR} does not look like the Vita3K tree")
endif()

# ---------------------------------------------------------------------------------- generated config
# Vita3K generates config/version.cpp and gitver.h when it configures the emulator, which this build
# does not (it stops after the externals: W2048_EXTERNALS_ONLY). They are written here instead, from
# Vita3K's own template, with the values of the pinned commit (the ones the reference build had).
set(W2048_CONFIG_DIR "${CMAKE_CURRENT_BINARY_DIR}/vita3k-config")
set(VITA3K_ORG_NAME "Vita3K")
set(VITA3K_APP_NAME "Vita3K")
set(VITA3K_APP_VERSION "v0.2.1")
set(GIT_COUNT 4339)
set(GIT_HASH "d83c0bf6")
set(VITA3K_GIT_REV "${GIT_HASH}")
set(VITA3K_OFFICIAL_UPDATE_BUILD 1)
configure_file("${VITA3K_DIR}/vita3k/config/src/version.cpp.in" "${W2048_CONFIG_DIR}/version.cpp")
file(WRITE "${W2048_CONFIG_DIR}/gitver.h"
    "#define APP_VER_HI 0\n#define APP_VER_MID 2\n#define APP_VER_LO 1\n#define APP_NUMBER ${GIT_COUNT}\n")

# ---------------------------------------------------------------------------------- the sources

# Vita3K's renderer, compiled here from its own sources (OpenGL backend included so that the
# library is self-contained; nothing in the port's own code paths selects it).
set(RENDERER_SOURCES
    ${VITA3K_DIR}/vita3k/renderer/src/gl/attribute_formats.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/gl/color_formats.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/gl/compile_program.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/gl/draw.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/gl/fence.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/gl/renderer.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/gl/ring_buffer.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/gl/overlay_renderer.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/gl/screen_render.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/gl/surface_cache.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/gl/sync_state.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/gl/texture_formats.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/gl/texture.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/gl/uniforms.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/vulkan/allocator.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/vulkan/context.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/vulkan/creation.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/vulkan/gxm_to_vulkan.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/vulkan/pipeline_cache.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/vulkan/renderer.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/vulkan/scene.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/vulkan/overlay_renderer.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/vulkan/screen_filters.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/vulkan/screen_renderer.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/vulkan/surface_cache.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/vulkan/sync_state.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/vulkan/texture.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/texture/cache.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/texture/format.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/texture/palette.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/texture/pvrt-dec.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/texture/replacement.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/texture/yuv.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/batch.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/creation.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/renderer.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/scene.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/shaders.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/state_set.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/sync.cpp
    ${VITA3K_DIR}/vita3k/renderer/src/transfer.cpp)

# Vita3K's GXP -> SPIR-V translator (R2): the shader module, compiled here from its own sources
# like the renderer is. It is what turns a guest program into a `VkShaderModule`, and it is
# self-contained - `util`, `gxm` and glslang/SPIRV-Cross, nothing from the emulator.
set(SHADER_SOURCES
    ${VITA3K_DIR}/vita3k/shader/src/translator/alu.cpp
    ${VITA3K_DIR}/vita3k/shader/src/translator/branch_cond.cpp
    ${VITA3K_DIR}/vita3k/shader/src/translator/data.cpp
    ${VITA3K_DIR}/vita3k/shader/src/translator/ialu.cpp
    ${VITA3K_DIR}/vita3k/shader/src/translator/illegal.cpp
    ${VITA3K_DIR}/vita3k/shader/src/translator/special.cpp
    ${VITA3K_DIR}/vita3k/shader/src/translator/texture.cpp
    ${VITA3K_DIR}/vita3k/shader/src/translator/utils.cpp
    ${VITA3K_DIR}/vita3k/shader/src/gxp_parser.cpp
    ${VITA3K_DIR}/vita3k/shader/src/spirv_recompiler.cpp
    ${VITA3K_DIR}/vita3k/shader/src/usse_decode_helpers.cpp
    ${VITA3K_DIR}/vita3k/shader/src/usse_disasm.cpp
    ${VITA3K_DIR}/vita3k/shader/src/usse_program_analyzer.cpp
    ${VITA3K_DIR}/vita3k/shader/src/usse_translator_entry.cpp
    ${VITA3K_DIR}/vita3k/shader/src/usse_utilities.cpp)

# The support modules the renderer links against (`target_link_libraries(renderer PUBLIC display
# mem stb shader glutil threads config util vkutil overlay)` in Vita3K's own CMakeLists), minus the
# ones the port replaces: `overlay` and `shader` are shimmed (see src/shim_emulator.cpp), and
# `display`/`config`/`threads`/`features` are header-only for the renderer's purposes.
set(SUPPORT_SOURCES
    ${VITA3K_DIR}/vita3k/mem/src/mem.cpp
    ${VITA3K_DIR}/vita3k/mem/src/allocator.cpp
    ${VITA3K_DIR}/vita3k/vkutil/src/objects.cpp
    ${VITA3K_DIR}/vita3k/vkutil/src/vkutil.cpp
    ${VITA3K_DIR}/vita3k/glutil/src/object.cpp
    ${VITA3K_DIR}/vita3k/glutil/src/shader.cpp
    ${VITA3K_DIR}/vita3k/gxm/src/attributes.cpp
    ${VITA3K_DIR}/vita3k/gxm/src/color.cpp
    ${VITA3K_DIR}/vita3k/gxm/src/gxp.cpp
    ${VITA3K_DIR}/vita3k/gxm/src/stream.cpp
    ${VITA3K_DIR}/vita3k/gxm/src/textures.cpp
    ${VITA3K_DIR}/vita3k/gxm/src/transfer.cpp
    ${VITA3K_DIR}/vita3k/util/src/logging.cpp
    ${VITA3K_DIR}/vita3k/util/src/fs_utils.cpp
    ${VITA3K_DIR}/vita3k/util/src/hash.cpp
    ${VITA3K_DIR}/vita3k/util/src/string_utils.cpp
    ${VITA3K_DIR}/vita3k/util/src/float_to_half.cpp
    ${W2048_CONFIG_DIR}/version.cpp)

set(PORT_SOURCES
    src/port_state.cpp
    src/shim_emulator.cpp
    src/capture.cpp
    # The command executor: the runtime's live sink and the replay tool submit through the same
    # code, so what renders a capture also renders a live run.
    src/port_commands.cpp
    # Frame/image measurement and swapchain readback.
    src/port_measure.cpp
    # The live session behind a C API: the runtime (plain C) is one of the two producers.
    src/port_live.cpp)

add_library(renderer_port STATIC ${RENDERER_SOURCES} ${SHADER_SOURCES} ${SUPPORT_SOURCES}
                              ${PORT_SOURCES})
target_include_directories(renderer_port PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    # The renderer sources' own directory: the port's A/B trace and digest helpers live next to the
    # renderer sources they instrument (vita3k/renderer/src/port_trace.h), because they are part of
    # the same patch to that tree.
    ${VITA3K_DIR}/vita3k/renderer/src
    ${VITA3K_DIR}/vita3k/renderer/include
    ${VITA3K_DIR}/vita3k/display/include
    ${VITA3K_DIR}/vita3k/emuenv/include
    ${VITA3K_DIR}/vita3k/mem/include
    ${VITA3K_DIR}/vita3k/util/include
    ${VITA3K_DIR}/vita3k/kernel/include
    ${VITA3K_DIR}/vita3k/rtc/include
    ${VITA3K_DIR}/vita3k/cpu/include
    ${VITA3K_DIR}/vita3k/nids/include
    ${VITA3K_DIR}/vita3k/shader/include
    ${VITA3K_DIR}/vita3k/features/include
    ${VITA3K_DIR}/vita3k/gxm/include
    ${VITA3K_DIR}/vita3k/glutil/include
    ${VITA3K_DIR}/vita3k/threads/include
    ${VITA3K_DIR}/vita3k/config/include
    ${VITA3K_DIR}/vita3k/input/include
    ${VITA3K_DIR}/vita3k/vkutil/include
    ${VITA3K_DIR}/vita3k/overlay/include
    ${VITA3K_DIR}/vita3k/app/include
    ${VITA3K_DIR}/vita3k/dialog/include
    ${VITA3K_DIR}/vita3k/lang/include
    ${VITA3K_DIR}/vita3k/io/include
    ${VITA3K_DIR}/vita3k/np/include
    ${VITA3K_DIR}/vita3k/module/include
    ${VITA3K_DIR}/vita3k/motion/include
    ${VITA3K_DIR}/vita3k/touch/include
    ${VITA3K_DIR}/vita3k/patch/include
    ${VITA3K_DIR}/vita3k/http/include
    ${VITA3K_DIR}/external/fmt/include
    # The translator builds its SPIR-V with SPIRV-Tools' builder (SpvBuilder.h), which glslang
    # vendors, and reads it back as GLSL with SPIRV-Cross (spirv_glsl.hpp); Vita3K's own shader
    # target gets both from its link lines.
    ${VITA3K_DIR}/external/glslang
    ${VITA3K_DIR}/external/SPIRV-Cross
    ${VITA3K_DIR}/external/spdlog/include
    ${VITA3K_DIR}/external/stb
    ${VITA3K_DIR}/external/glad/include
    ${VITA3K_DIR}/external/ddspp
    ${VITA3K_DIR}/external/concurrentqueue
    ${VITA3K_DIR}/external/ffmpeg/include
    ${VITA3K_DIR}/external/xxHash/cmake_unofficial/..
    ${VITA3K_DIR}/external/VulkanMemoryAllocator-Hpp/Vulkan-Headers/include
    ${VITA3K_DIR}/external/VulkanMemoryAllocator-Hpp/include
    ${VITA3K_DIR}/external/VulkanMemoryAllocator-Hpp/VulkanMemoryAllocator/include
    ${VITA3K_DIR}/external/sdl/include
    ${VITA3K_BUILD_DIR}/external/sdl/include-revision
    ${W2048_CONFIG_DIR})
target_compile_definitions(renderer_port PUBLIC
    BOOST_ATOMIC_NO_LIB BOOST_FILESYSTEM_NO_LIB SPDLOG_COMPILED_LIB SPDLOG_FMT_EXTERNAL
    SPDLOG_NO_THREAD_ID __cpp_lib_expected=202211L)
target_compile_options(renderer_port PUBLIC -w -Wno-nullability-completeness)

# ------------------------------------------------------------------------------- third party
# The Vulkan loader by its SONAME, as the Makefile links it: `libvulkan-dev` (the libvulkan.so symlink and
# the headers FindVulkan wants) is not needed for a machine that only has `libvulkan1`. The headers are
# the ones Vita3K vendors.
find_package(Vulkan QUIET)
if(NOT TARGET Vulkan::Vulkan)
    add_library(Vulkan::Vulkan INTERFACE IMPORTED)
    set_target_properties(Vulkan::Vulkan PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${VITA3K_DIR}/external/VulkanMemoryAllocator-Hpp/Vulkan-Headers/include"
        INTERFACE_LINK_LIBRARIES "-l:libvulkan.so.1")
endif()
find_library(SDL3_LIB SDL3 PATHS ${VITA3K_LIBS}/sdl/Release NO_DEFAULT_PATH)
find_library(FMT_LIB fmt PATHS ${VITA3K_LIBS}/fmt/Release NO_DEFAULT_PATH)
find_library(SPDLOG_LIB spdlog PATHS ${VITA3K_LIBS}/spdlog/Release NO_DEFAULT_PATH)
find_library(GLAD_LIB glad PATHS ${VITA3K_LIBS}/Release NO_DEFAULT_PATH)
find_library(XXHASH_LIB xxhash PATHS ${VITA3K_LIBS}/xxHash/cmake_unofficial/Release NO_DEFAULT_PATH)
find_library(MINIZ_LIB miniz PATHS ${VITA3K_LIBS}/Release NO_DEFAULT_PATH)
find_library(SPIRV_CROSS_LIB spirv-cross-core PATHS ${VITA3K_LIBS}/SPIRV-Cross/Release NO_DEFAULT_PATH)
# The translator generates GLSL as well as SPIR-V (SPIRV-Cross turns its SPIR-V back into GLSL,
# which is how the OpenGL backend and the `--dump-glsl` path get their text).
find_library(SPIRV_CROSS_GLSL_LIB spirv-cross-glsl PATHS ${VITA3K_LIBS}/SPIRV-Cross/Release NO_DEFAULT_PATH)
find_library(GLSLANG_LIB glslang PATHS ${VITA3K_LIBS}/glslang/glslang/Release NO_DEFAULT_PATH)
find_library(GENERICCODEGEN_LIB GenericCodeGen PATHS ${VITA3K_LIBS}/glslang/glslang/Release NO_DEFAULT_PATH)
find_library(MACHINEINDEP_LIB MachineIndependent PATHS ${VITA3K_LIBS}/glslang/glslang/Release NO_DEFAULT_PATH)
find_library(OSDEPENDENT_LIB OSDependent PATHS ${VITA3K_LIBS}/glslang/glslang/OSDependent/Unix/Release NO_DEFAULT_PATH)
find_library(SPIRV_LIB SPIRV PATHS ${VITA3K_LIBS}/glslang/SPIRV/Release NO_DEFAULT_PATH)

target_link_libraries(renderer_port PUBLIC
    Vulkan::Vulkan
    ${SDL3_LIB} ${FMT_LIB} ${SPDLOG_LIB} ${GLAD_LIB} ${XXHASH_LIB} ${MINIZ_LIB}
    ${SPIRV_CROSS_LIB} ${SPIRV_CROSS_GLSL_LIB} ${GLSLANG_LIB} ${GENERICCODEGEN_LIB}
    ${MACHINEINDEP_LIB}
    ${OSDEPENDENT_LIB} ${SPIRV_LIB}
    OpenSSL::Crypto
    dl m pthread)
# boost::filesystem is only wanted by the tool targets (shader-batch); the live link does not use it.
find_library(BOOST_FILESYSTEM_LIB boost_filesystem)
if(BOOST_FILESYSTEM_LIB)
    target_link_libraries(renderer_port PUBLIC ${BOOST_FILESYSTEM_LIB})
endif()
find_package(OpenSSL REQUIRED)

# ----------------------------------------------------------------------------------- the tools

# replay: the capture playback tool (worker-1's typed capture work drives it).
add_executable(replay src/replay_main.cpp)
target_link_libraries(replay PRIVATE renderer_port)

# shader-batch: the ahead-of-time translator of the whole program census (R2). It needs the
# translator and nothing else from the port - no device, no window - which is the point: the
# census is a host-side job.
add_executable(shader-batch src/shader_batch_main.cpp)
target_link_libraries(shader-batch PRIVATE renderer_port)

# texture-batch: decodes the game's .gxt textures through the ported texture code (R1). It
# needs no device either: `TextureCache` is abstract and the tool records where a backend
# would upload.
add_executable(texture-batch src/texture_batch_main.cpp)
target_link_libraries(texture-batch PRIVATE renderer_port)

# Vita3K's Release build compiles its third-party libraries to LLVM bitcode (it builds with LTO),
# so the link has to go through the LTO plugin to consume them. That is also why these
# prebuilt .a files cannot simply be replaced by a system package: they are the same LLVM the
# port is compiled with.
target_link_options(replay PRIVATE -flto)
target_link_options(shader-batch PRIVATE -flto)
target_link_options(texture-batch PRIVATE -flto)

# FFmpeg (the renderer's YUV path converts video frames with libswscale): the machine has the
# runtime libraries but not the -dev symlinks, so link the versioned names directly.
set(FFMPEG_SEARCH /usr/lib/${CMAKE_LIBRARY_ARCHITECTURE} /usr/lib64 /usr/lib /usr/local/lib)
set(FFMPEG_SWSCALE)
set(FFMPEG_AVUTIL)
foreach(d ${FFMPEG_SEARCH})
    file(GLOB _s ${d}/libswscale.so.*)
    file(GLOB _a ${d}/libavutil.so.*)
    if(NOT FFMPEG_SWSCALE AND _s AND _a)
        set(FFMPEG_SWSCALE ${_s})
        set(FFMPEG_AVUTIL ${_a})
    endif()
endforeach()
if(FFMPEG_SWSCALE AND FFMPEG_AVUTIL)
    list(GET FFMPEG_SWSCALE 0 FFMPEG_SWSCALE_LIB)
    list(GET FFMPEG_AVUTIL 0 FFMPEG_AVUTIL_LIB)
    target_link_libraries(renderer_port PUBLIC ${FFMPEG_SWSCALE_LIB} ${FFMPEG_AVUTIL_LIB})
else()
    message(WARNING "libswscale/libavutil not found; the renderer's YUV path will not link")
endif()
