# Third-party notices

w2k48-recomp is licensed GPL-3.0-or-later (see `LICENSE`). It derives from Vita3K and Project
Nativ (both GPL-2.0-or-later) and its binary is a combined work with Apache-2.0 components
(SPIRV-Cross, glslang, the OpenSSL 3 and Vulkan loader system libraries). Apache-2.0 is
compatible with GPLv3 but not with GPL-2.0-only; the combination is therefore conveyed under
GPL-3.0-or-later terms.

No binaries of any of these are distributed by this project: third-party sources are fetched
from their upstream locations by the build, at the pinned versions, on your machine. The
licences below are those of the upstream projects; read the licence files in each upstream tree.
Components marked "build-time" are not linked into the program you run.

## Code derived from other projects

| Component | Where | Licence | Upstream |
|---|---|---|---|
| Vita3K: renderer, GXM, shader translator, util sources compiled into `librenderer_port.a`; our patch series (`src/renderer/patches/`) modifies them | `third_party/Vita3K` (submodule, pinned `d83c0bf68c20af1da0fce847eb0ef8e1769f407c`) | GPL-2.0-or-later | https://github.com/Vita3K/Vita3K |
| Vita3K behaviour, field by field (SceGxm, SceNet, audio decode, ...), reimplemented in C in `src/runtime/gxm.c`, `net.c`, `audiodec.c` and the renderer glue in `src/renderer/src/` | those files | GPL-2.0-or-later (Copyright Vita3K team) | https://github.com/Vita3K/Vita3K |
| Project Nativ: SceNgs audio engine ported to `src/runtime/ngs.c` | that file | GPL-2.0-or-later | https://github.com/TheLostPantheon/nativ |

## Vendored in this repository

| Component | Where | Licence | Upstream |
|---|---|---|---|
| LibAtrac9 (ATRAC9 decoder), (c) 2018 Alex Barney, via Nativ | `third_party/libatrac9` | MIT | https://github.com/Thealexbarney/LibAtrac9 |
| vgmstream: HE-VAG coefficient table (`psv_decoder.c`) | `third_party/hevag/hevag_coefs.h` | ISC, (c) 2008-2025 Gashlin, Fastelbja, Elfert, bnnm, Snowhill and others (notice in the file header) | https://github.com/vgmstream/vgmstream |

## Fetched by the build and statically linked

(Through the pinned Vita3K submodule tree and its nested submodules.)

| Component | Licence | Upstream |
|---|---|---|
| SDL3 | zlib | https://github.com/libsdl-org/SDL |
| fmt | MIT | https://github.com/fmtlib/fmt |
| spdlog | MIT | https://github.com/gabime/spdlog |
| glad (generated loader) | public domain / MIT (khrplatform.h) | https://github.com/Dav1dde/glad |
| xxHash (library) | BSD-2-Clause | https://github.com/Cyan4973/xxHash |
| miniz | MIT | https://github.com/richgel999/miniz |
| SPIRV-Cross | Apache-2.0 | https://github.com/KhronosGroup/SPIRV-Cross |
| glslang | BSD-3-Clause, BSD-2-Clause, MIT, Apache-2.0 (see its `LICENSE.txt`) | https://github.com/KhronosGroup/glslang |
| FFmpeg core: libavutil, libswscale, libswresample (and libavcodec/libavformat archives from the same prebuilt zip) | LGPL-2.1-or-later | https://github.com/Vita3K/ffmpeg-core |
| PowerVR SDK texture decoder (`pvrt-dec.cpp`, inside Vita3K) | MIT, Imagination Technologies | https://github.com/powervr-graphics/Native_SDK |
| SMAA lookup tables (`AreaTex.h`, `SearchTex.h`, inside Vita3K) | MIT, Jimenez et al. | https://github.com/iryoku/smaa |
| AMD FidelityFX FSR1 (`ffx_a.h`, `ffx_fsr1.h`, inside Vita3K) | MIT, (c) 2021 Advanced Micro Devices | https://github.com/GPUOpen-Effects/FidelityFX-FSR |

## Header-only, used at compile time

| Component | Licence | Upstream |
|---|---|---|
| Vulkan-Headers | Apache-2.0 OR MIT (we use the MIT option) | https://github.com/KhronosGroup/Vulkan-Headers |
| VulkanMemoryAllocator | MIT, AMD | https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator |
| VulkanMemoryAllocator-Hpp | CC0-1.0 | https://github.com/YaaZ/VulkanMemoryAllocator-Hpp |
| stb | MIT or public domain | https://github.com/nothings/stb |
| ddspp | MIT | https://github.com/redorav/ddspp |
| concurrentqueue | BSD-2-Clause or BSL-1.0 | https://github.com/cameron314/concurrentqueue |
| Boost (headers) | BSL-1.0 | https://www.boost.org |

## Build-time tools only (not in the program you run)

| Component | Licence | Upstream |
|---|---|---|
| dynarmic, Vita3K fork (A32 frontend used by the translator, fuzzer and block-diff tools), (c) 2017 merryhime | 0BSD | https://github.com/Vita3K/dynarmic |
| dynarmic's own dependencies (mcl, xbyak, zydis, robin-map, oaknut, biscuit, catch, fmt) | MIT / BSD-3-Clause / BSL-1.0 | via dynarmic |

## System libraries (dynamically linked, not distributed)

| Library | Licence |
|---|---|
| OpenSSL 3 (`libcrypto`) | Apache-2.0 |
| Vulkan loader | Apache-2.0 |
| zlib | zlib |
| ALSA, PulseAudio, X11, Wayland, libudev, libdbus, libdrm (loaded by SDL3 at run time) | various; see your distribution |
| libstdc++, libgcc, glibc | GPL-3.0-or-later with runtime exception / LGPL-2.1-or-later |

## Not distributed, not covered

The game, its code, data and any program built from them belong to their owners and are not
part of this project's licence. "Sony", "PlayStation", "PS Vita" and "WipEout" are trademarks of
their owners.

## Checks made for this list

- FFmpeg core: the prebuilt libraries' embedded configure line has no `--enable-gpl`, `--enable-nonfree`
  or `--enable-version3`, and enables only a small set of decoders and demuxers, so the LGPL-2.1-or-later
  entry above holds. Checked on the libraries the build fetched (2026-11).
- dynarmic: no dynarmic symbol is present in the linked live binary (`nm`); it is used only by the
  translator and the test tools.
- `src/renderer/src/` holds this project's own files (each carries a GPL-3.0-or-later header with a
  "Parts derived from Vita3K" line). The Vita3K sources that are compiled into the renderer port are not
  copied: they come from the pinned `third_party/Vita3K` submodule with their own headers intact, and are
  changed only by the patch series.
- HE-VAG table: the ISC notice is kept in the header of `hevag_coefs.h`, which is the file the licence
  requires it to travel with; there is no separate licence file.
- VulkanMemoryAllocator-Hpp: upstream is https://github.com/YaaZ/VulkanMemoryAllocator-Hpp, the URL Vita3K's
  `.gitmodules` uses.

