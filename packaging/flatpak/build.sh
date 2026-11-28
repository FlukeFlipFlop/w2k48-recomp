#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

# Runs inside the flatpak-builder sandbox (no network), after the w2048-import module. The work tree is mounted
# read-only at $W2K48_SRC; this module copies the project's own small sources and Vita3K into its build dir.
# W2048_STAGE (from the manifest):
#   port = stop after the Vita3K externals and the renderer port (about 6 min at -j4; for testing the packaging)
#   full = also the translation and the live link, then `make install PREFIX=/app` (about 50 min, ~10 GB at -j4)
set -euxo pipefail
# flatpak-builder sets FLATPAK_BUILDER_N_JOBS from --jobs (configure.py writes --jobs=4 into build/flatpak/build.sh)
J=${FLATPAK_BUILDER_N_JOBS:-4}
src=$W2K48_SRC
game=/app/share/w2k48-recomp/game
# the project's own sources (everything tracked or not that the build reads), not build/ (outputs, the imported game,
# the Flatpak state), dist/, cache/ or the Vita3K submodule (copied below)
tar -C "$src" --exclude=./build --exclude=./dist --exclude=./cache --exclude=./.git --exclude=./third_party/Vita3K \
    -cf - . | tar -xf -
du -sh . | sed 's/^/copied own sources: /'
mkdir -p third_party
cp -a "$src/third_party/Vita3K" third_party/Vita3K
du -sh third_party/Vita3K | sed 's/^/copied Vita3K: /'
# The checkout may already carry our port patches (a native build ran tools/vita3k_prepare.sh in it): restore the
# copy to the pinned commit first, so the patch series applies to pristine files. A throwaway index keeps the
# read-only mounted .git untouched.
v3k_git=$(git -C "$src/third_party/Vita3K" rev-parse --absolute-git-dir)
(
    cd third_party/Vita3K
    export GIT_INDEX_FILE=$OLDPWD/vita3k-reset.index
    git --git-dir="$v3k_git" --work-tree=. read-tree HEAD
    git --git-dir="$v3k_git" --work-tree=. checkout-index -a -f
    git --git-dir="$v3k_git" --work-tree=. ls-files -o --exclude-standard -z | xargs -0 -r rm -f
)
rm -f vita3k-reset.index
# The copy's .git files (its own and every nested submodule's) point into the read-only mounted checkout's .git/modules.
# Make the copy a repository of its own, with one baseline commit, so tools/vita3k_prepare.sh can diff, apply and stamp.
find third_party/Vita3K -name .git -type f -delete
git -C third_party/Vita3K init -q
git -C third_party/Vita3K add -A
git -C third_party/Vita3K -c user.name=w2k48-build -c user.email=build@localhost commit -q -m "baseline: copy of the pinned Vita3K tree"
mkdir -p build/game
cp "$game/eboot.elf" build/game/eboot.elf
want_elf=$(awk '$2=="eboot.elf"{print $1}' data/eboot.sha256)
echo "$want_elf  build/game/eboot.elf" | sha256sum -c -
# the pinned FFmpeg zip (sha256 from data/deps.sha256) goes where Vita3K's CMake looks
mkdir -p build/vita3k/external
echo "$W2K48_FFMPEG_SHA256  $W2K48_FFMPEG_ZIP" | sha256sum -c -
cp "$W2K48_FFMPEG_ZIP" build/vita3k/external/ffmpeg.zip
tools/fetch_deps.sh --check
clang++ --version | head -1; gcc --version | head -1; cmake --version | head -1; ninja --version
# w2048-toolchain.cmake (env CMAKE_TOOLCHAIN_FILE) works around cmake 4.5 + clang 21 std-module path resolution.
# The SDK has no Boost: the port needs only the header-only copy in the Vita3K tree.
export CPLUS_INCLUDE_PATH=$PWD/third_party/Vita3K/external/boost
make -j"$J" port JOBS="$J"
ls -la build/renderer/librenderer_port.a
if [ "${W2048_STAGE:-full}" = full ]; then
    make -j"$J" install PREFIX=/app JOBS="$J"
fi
