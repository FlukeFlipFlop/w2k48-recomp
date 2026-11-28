#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

# Make third_party/Vita3K (the submodule, pinned at the commit the patches were made against) ready to
# build the externals and the renderer port from: the nested submodules the build reads (checked, not fetched), and the
# `port` patches of src/renderer/patches/series applied in order.
#
#   tools/vita3k_prepare.sh [VITA3K_DIR]        (default: third_party/Vita3K)
#
# Idempotent. The result is stamped in the submodule's git dir with the hash of the patch set and of
# the resulting tree (git diff + untracked files). Later runs:
#   - stamp matches the patches and the tree  -> nothing to do;
#   - tree matches the stamp, patches changed -> reset the tree and re-apply (the tree is ours);
#   - tree is clean (never patched)           -> apply;
#   - anything else (a dirty tree we did not make) -> stop with a message, touch nothing.
# Checking one patch alone proves nothing: the patches stack (GUARDRAILS, "Validate patches as a chain").
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
v3k=${1:-${VITA3K_DIR:-$root/third_party/Vita3K}}
case $v3k in /*) ;; *) v3k=$root/$v3k ;; esac
patches=$root/src/renderer/patches
series=$patches/series

[[ -e $v3k/.git ]] || { echo "error: $v3k is not checked out; run: git submodule update --init --recursive --depth 1" >&2; exit 1; }

# Nested submodules the walker and the port link against. This script never fetches: `make` runs with no
# network after a recursive checkout, so a missing one is an error that names the command to run.
nested=(external/dynarmic external/sdl external/fmt external/spdlog external/glslang external/SPIRV-Cross
        external/xxHash external/ffmpeg external/VulkanMemoryAllocator-Hpp external/LibAtrac9
        external/concurrentqueue external/stb external/pugixml external/yaml-cpp external/printf
        external/psvpfstools external/libfat16 external/capstone external/dlmalloc external/cubeb
        external/dirent external/vita-toolchain external/nativefiledialog-extended external/tracy
        external/googletest external/substitute external/libadrenotools external/boost)
missing=()
for m in "${nested[@]}"; do
    # a checked-out submodule has a .git file; a copy of the tree (the Flatpak build) has none, only the files
    [[ -e $v3k/$m/.git || -n $(ls -A "$v3k/$m" 2>/dev/null) ]] || missing+=("$m")
done
if (( ${#missing[@]} )); then
    echo "error: nested submodules of $v3k are not checked out (no network is used by make): ${missing[*]}" >&2
    echo "       From the repository root run:  git submodule update --init --recursive --depth 1" >&2
    echo "       or only these:  git -C $v3k submodule update --init --recursive --depth 1 ${missing[*]}" >&2
    exit 1
fi

gitdir=$(git -C "$v3k" rev-parse --absolute-git-dir)
stamp=$gitdir/w2048-patched

mapfile -t port < <(awk '$1=="port"{print $2}' "$series")
patch_hash=$(cd "$patches" && cat "${port[@]}" | sha256sum | cut -d' ' -f1)

tree_hash() {
    {
        git -C "$v3k" diff --binary HEAD --ignore-submodules=all
        git -C "$v3k" ls-files -o --exclude-standard -z | sort -z | (cd "$v3k" && xargs -0 -r sha256sum)
    } | sha256sum | cut -d' ' -f1
}
dirty() { [[ -n $(git -C "$v3k" status --porcelain --ignore-submodules=all) ]]; }

cur=$(tree_hash)
if [[ -f $stamp ]]; then
    read -r old_patch old_tree < "$stamp"
    if [[ $old_tree == "$cur" && $old_patch == "$patch_hash" ]]; then
        echo "[prepare] $v3k carries the ${#port[@]} port patches (stamp matches)"; exit 0
    fi
    if [[ $old_tree == "$cur" ]]; then
        echo "[prepare] patch set changed; resetting $v3k and re-applying"
        git -C "$v3k" checkout -q -- . && git -C "$v3k" clean -fdq
    else
        echo "error: $v3k has changes this script did not make (tree hash differs from its stamp)." >&2
        echo "       Move them aside or reset the tree (git -C $v3k checkout -- . && git -C $v3k clean -fd)." >&2
        exit 1
    fi
elif dirty; then
    echo "error: $v3k is modified and was not patched by this script; refusing to touch it." >&2
    exit 1
fi

for p in "${port[@]}"; do
    echo "[prepare] apply $p"
    git -C "$v3k" apply --whitespace=nowarn "$patches/$p"
done
echo "$patch_hash $(tree_hash)" > "$stamp"
echo "[prepare] done: ${#port[@]} port patches applied"
