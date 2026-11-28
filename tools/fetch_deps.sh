#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

# The one networked step of the build (besides `git clone --recursive`): Vita3K's prebuilt FFmpeg libraries.
# Vita3K's external/ffmpeg CMake downloads
#   https://github.com/Vita3K/ffmpeg-core/releases/download/<short sha of the ffmpeg submodule>/ffmpeg-linux-x64.zip
# to ${CMAKE_BINARY_DIR}/external/ffmpeg.zip when it is absent. `make` never lets it: it fails early unless
# that file is present and matches the sha256 pinned in data/deps.sha256.
#
#   tools/fetch_deps.sh                 download, verify, place at build/vita3k/external/ffmpeg.zip
#   tools/fetch_deps.sh --check         only verify an existing zip (what make runs); no network
#   tools/fetch_deps.sh --build-dir DIR use DIR instead of build/vita3k
#   tools/fetch_deps.sh --force         replace an existing zip that does not match the pin
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
build=${VITA3K_BUILD:-$root/build/vita3k}
v3k=${VITA3K_DIR:-$root/third_party/Vita3K}
check=0 force=0
while [[ $# -gt 0 ]]; do
    case $1 in
        --check) check=1 ;;
        --force) force=1 ;;
        --build-dir) build=$2; shift ;;
        *) echo "usage: $0 [--check] [--force] [--build-dir DIR]" >&2; exit 2 ;;
    esac
    shift
done
case $build in /*) ;; *) build=$root/$build ;; esac
case $v3k in /*) ;; *) v3k=$root/$v3k ;; esac

# fields: sha256, asset name, ffmpeg-core release tag (short sha of the ffmpeg submodule)
read -r want name pinned_tag _ < "$root/data/deps.sha256"
dest=$build/external/ffmpeg.zip
sha_of() { sha256sum "$1" | cut -d' ' -f1; }

if [[ -f $dest ]]; then
    got=$(sha_of "$dest")
    if [[ $got == "$want" ]]; then echo "[deps] $dest matches the pinned sha256"; exit 0; fi
    if [[ $check == 1 || $force == 0 ]]; then
        echo "error: $dest has sha256 $got, not the pinned $want (data/deps.sha256)." >&2
        echo "       Run tools/fetch_deps.sh --force to replace it with the pinned release (move the old file aside first if you want to keep it)." >&2
        exit 1
    fi
elif [[ $check == 1 ]]; then
    echo "error: $dest is missing. Run tools/fetch_deps.sh (the only networked build step) before make." >&2
    exit 1
fi

tag=$(git -C "$v3k/external/ffmpeg" rev-parse --short HEAD 2>/dev/null) || {
    echo "error: $v3k/external/ffmpeg is not checked out; run: git submodule update --init --recursive --depth 1" >&2; exit 1; }
if [[ $tag != "$pinned_tag" ]]; then
    echo "warning: the ffmpeg submodule is at $tag but the pin is for $pinned_tag; the hash will probably not match." >&2
fi
url=https://github.com/Vita3K/ffmpeg-core/releases/download/$tag/$name
mkdir -p "$(dirname "$dest")"
tmp=$(mktemp "$dest.XXXXXX")
trap 'rm -f "$tmp"' EXIT
echo "[deps] downloading $url"
curl -fL --retry 3 -o "$tmp" "$url"
got=$(sha_of "$tmp")
if [[ $got != "$want" ]]; then
    echo "error: downloaded file has sha256 $got, expected $want; not placing it." >&2
    exit 1
fi
chmod 644 "$tmp"
mv -f "$tmp" "$dest"
trap - EXIT
echo "[deps] placed $dest"
