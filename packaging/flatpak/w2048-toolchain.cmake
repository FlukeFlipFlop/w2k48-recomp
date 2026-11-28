# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

# clang 21 in the SDK reports libstdc++.modules.json under /lib/x86_64-linux-gnu, whose relative
# "../../include/c++/..." then resolves (without following the /lib -> usr/lib symlink) to /include/...
# and cmake 4.x's std-module synth target fails. Point it at the real /usr path.
set(CMAKE_CXX_STDLIB_MODULES_JSON /usr/lib/x86_64-linux-gnu/libstdc++.modules.json)
