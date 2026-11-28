# Building

Everything here is built on your machine from your own game files. No binary is ever distributed.
The pieces marked **[planned]** are not done yet.

## 0. What you need first

- Your game: `PCSA00015.zip` (base), `PCSA00015_patch.zip` (update 01.04) and
  `PCSA00015_addc.zip` (DLC; setup requires all three). See the hashes in [README.md](README.md).
- Linux x86-64, glibc 2.38+, a Vulkan driver.
- About 12 GB RAM free at 4 jobs (about 10 GB peak).
- Disk, measured on the author's machine: `build/game/` 4.3 GB, `cache/` 0.4 GB. Native build: `build/`
  about 23 GB (plan 30 GB free in all). Flatpak build: `build/flatpak/state/` about 7 GB, the
  `build/flatpak/` staging directory about 7 GB and the bundle `dist/` 1.6 GB (plan 25 GB
  free in all). Both can be deleted after the build.

## 1. Clone

A shallow recursive clone keeps the download small. It is the one step that needs the network
besides the dependency fetch below:

```
git clone --recursive --shallow-submodules https://github.com/FlukeFlipFlop/w2k48-recomp
cd w2k48-recomp
git checkout <release-tag>    # optional: a tagged, reviewed state
```

Use a clone, not GitHub's "Source code (zip)" / "(tar.gz)" release archives: those are made by `git archive`, which leaves
the `third_party/Vita3K` submodule directory empty and has no `.git`, so `configure.py` refuses to run and the build
cannot work. If you cloned without `--recursive`, run `git submodule update --init --recursive --depth 1`.

`third_party/Vita3K` is upstream Vita3K, pinned. Do not edit it by hand: the patches in
`src/renderer/patches/` (listed in `series`) are applied to it by `tools/vita3k_prepare.sh`.
That script never fetches: it only checks that the nested submodules are present and applies the
patches, so the build after the fetch step needs no network.

## 2. The one networked step: fetch

Besides the recursive clone, the build needs Vita3K's prebuilt FFmpeg static libraries
(`github.com/Vita3K/ffmpeg-core`, a pinned release asset). `tools/fetch_deps.sh` downloads it
and checks it against the sha256 in `data/deps.sha256` (`--check` verifies an existing
file with no network; `make` runs that check). The zip lives at `build/vita3k/external/ffmpeg.zip`, one copy for both the native and the Flatpak build; `python3 configure.py` fetches it there (or finds it already there) and the Flatpak build copies it into its sandbox. Read the scripts before running them. After this
step the build needs no network (the Flatpak build runs with the network off).

Note: the FFmpeg release asset was re-uploaded upstream at some point, so a locally cached copy
may not match the current asset. The build accepts only the file whose sha256 is pinned in
`data/deps.sha256`; a file that does not match is refused, and you should not work around
that. No behavioural comparison of the old and the re-uploaded asset has been recorded.

## 3. Flatpak path (recommended)

The Flatpak builds inside a sandbox with the network off, then runs the app sandboxed with GPU,
display, audio and gamepad access and read-only access to the game data.

The host needs `flatpak`, `python3` (3.8 or newer, standard library only) and `git`. The game import and the translation run
inside the Flatpak SDK, the build inside `org.flatpak.Builder`. `configure.py` installs nothing: it prints the exact
`flatpak install --user flathub ...` command for any missing ref (Builder, `org.freedesktop.Sdk//25.08`,
`Platform//25.08`, `Sdk.Extension.llvm21//25.08`; about 6 GB).

```
python3 configure.py --game /path/to/PCSA00015*.zip   # or a Vita3K data directory; see below
# ...it writes the build command to build/flatpak/build.sh, prints it, and prints the install and run commands:
bash build/flatpak/build.sh
flatpak install --user dist/w2k48-recomp.flatpak
flatpak run io.github.flukeflipflop.w2k48-recomp
```

`python3 configure.py --game PATH...` (repeatable; a shell glob is fine):

1. checks flatpak and the four refs, and prints the install command for what is missing;
2. fetches, idempotently, the git submodules, the FFmpeg zip (sha256-pinned) and nothing else: this is the only
   network step;
3. checks that every `--game` path exists and is readable (nothing more), writes the manifest
   `build/flatpak/<app-id>.yml`, the AppStream metainfo and the build command (`build/flatpak/build.sh`), and prints them.

`--game` takes your own dump in any of these forms: zips of the base game, of the 01.04 patch and of the DLC (any
names, recognised by their PARAM.SFO); a Vita3K data directory (`ux0/app/PCSA00015`, `ux0/addcont/PCSA00015`; where
Vita3K installs a patch is `ux0/patch/PCSA00015`, a directory with the patch merged into `ux0/app` works too); a directory
with `eboot.elf` and `data/`; or a directory of zips. `.pkg` files are not supported (see "Why not .pkg" in the README): install them with Vita3K first and pass its data directory.

The build is two steps in one command. The first module (`w2048-import`) builds `src/importer`, a small tool made of a few
Vita3K sources, reads your inputs, decrypts the eboot, and checks the decrypted `eboot.elf` against
`data/eboot.sha256` and every file of `build/game/data` against `data/game-data.sha256` (path, size, sha256;
hashes only). A wrong version (for example the base game at APP_VER 01.00 without the patch), a missing patch or DLC or a
damaged file stops the build there, within a couple of minutes and with a message, before the translation starts. The later
modules translate and link, and the bundle `dist/w2k48-recomp.flatpak` is written.

Nothing is cloned or copied by flatpak-builder: the work tree and each `--game` path are mounted read-only into the
build sandbox (`build-args: --filesystem=<path>:ro`), so no commit is needed and the 4.5 GB of game data is not duplicated
as a source. The version (`flatpak info`) comes from `git describe --tags` on HEAD (`X.Y.Z` on a `vX.Y.Z` tag,
`X.Y.Z-dev.N+g<sha12>` after it, `0.0.0-dev.<UTC commit time>+g<sha12>` with no tag) and ends in `.dirty` when the tree has
uncommitted changes. flatpak-builder's module cache cannot see a mount, so `configure.py` puts a content key of what each module
reads into the manifest: the import module's key is made of the importer's files and the sha256 of every input file (hashed once and
cached in `build/flatpak/game-hash-cache.json` by path, size and mtime, so touching a file does not change the key, only changing its
content does); the translation module's key is made of `src/`, `data/`, `third_party/` (not Vita3K), the Makefile, the two
`tools/` scripts it runs, the Flatpak build script and the Vita3K commit. Documentation (any `*.md`) is in neither key. Change a source or an input and run `python3 configure.py` again to invalidate
the right modules.

`python3 configure.py --clean` lists everything under `build/` with its size (the generated manifest and Flatpak state in
`build/flatpak/`, the FFmpeg download, the native build, the imported game in `build/game/`) and asks before removing
`build/` (`--yes` skips the question). It keeps `dist/` (the package), the fetched submodules and your inputs.

- Time: the import takes about 1.5 minutes (measured: 96 s from zips, including the tool build); the translation about 50 minutes
  at 3 jobs (measured earlier: 49 min, including the Vita3K libraries; about 6.8 million lines of C). `configure.py` writes 4 jobs into
  `build/flatpak/build.sh` (peak memory near 10 GB); `python3 configure.py --jobs N ...` changes that, and it only warns when less than 11 GB RAM is available.
- Disk: the game data is kept twice during the build (the app tree and flatpak-builder's cache), about 4 GB each; plan 25 GB
  free in all. `python3 configure.py --clean` frees it; the bundle in `dist/` is about 1.6 GB.
- The compilers are the SDK's (gcc 15 and clang 21). Both are stricter than Ubuntu 24.04's; the
  project builds with them.
- The bundle contains your game files (eboot.elf and data/, installed under
  `/app/share/w2k48-recomp/game`, read-only). It is personal: never share it.
- Network at run time is off; see the next section for online play.
- Shaders and pipelines are compiled as first used and cached under the app's cache directory.
  **[planned]** A precompile with a progress bar at first start.
- Gamepads: the manifest uses `--device=input` (flatpak 1.15.6 or newer; older versions need
  `--device=all`). The Steam Deck is untested.

### Running the Flatpak and passing options

- **Options.** Arguments after `flatpak run io.github.flukeflipflop.w2k48-recomp` go straight to the game, for
  example `flatpak run io.github.flukeflipflop.w2k48-recomp --res-scale 2 --fullscreen`. `--help` lists them.
- **Saves.** They are in `~/.local/share/w2k48-recomp/savedata` on the host. That directory is
  kept when you uninstall or upgrade the app, and a native build uses the same one. To use another
  directory, grant it and name it:
  `flatpak override --user --filesystem=<dir> io.github.flukeflipflop.w2k48-recomp`, then start with
  `--savedata <dir>`.
- **Persistent settings.** Set the environment once instead of typing options each time:
  `flatpak override --user --env=W2048_RES_SCALE=2 io.github.flukeflipflop.w2k48-recomp`. The variables are
  `W2048_RES_SCALE`, `W2048_FULLSCREEN`, `W2048_SCREEN_FILTER`, `W2048_ANISO` and
  `W2048_AUDIO_BACKEND`, the same settings as `--res-scale`, `--fullscreen`, `--screen-filter`,
  `--aniso` and `--audio-backend`. Undo with `flatpak override --user --reset io.github.flukeflipflop.w2k48-recomp`.
- **Caches and logs.** Under `~/.var/app/io.github.flukeflipflop.w2k48-recomp/` (`cache/w2k48-recomp`,
  `.local/state/w2k48-recomp/logs`). Deleting the cache is safe; it is rebuilt.
- **Online play.** Off by default. Grant the network and ask for it:
  `flatpak override --user --share=network io.github.flukeflipflop.w2k48-recomp`, then
  `flatpak run io.github.flukeflipflop.w2k48-recomp --online`, optionally with `--online-muis ENDPOINT` and
  `--online-svo ENDPOINT` (a dotted IPv4 address, optional `:port`) and `--online-username NAME`.
  Undo with `flatpak override --user --unshare=network io.github.flukeflipflop.w2k48-recomp`.
- **Your game is in the bundle.** `dist/w2k48-recomp.flatpak` and the installed app contain your
  game files. Do not upload or give it to anyone.
- Permissions and what each also allows: [SECURITY.md](SECURITY.md#flatpak-permissions).

## 4. Native path (developers)

Ubuntu 24.04 is the tested system: gcc 13 for the translated code, clang 18 and lld for Vita3K's
libraries and the renderer port (they need C++23 and LTO bitcode).

```
sudo apt-get install --no-install-recommends \
  build-essential git ca-certificates python3 clang lld cmake ninja-build pkg-config \
  libssl-dev zlib1g-dev libvulkan1 libvulkan-dev mesa-vulkan-drivers \
  libx11-dev libxext-dev libxcursor-dev libxi-dev libxfixes-dev libxrandr-dev libxss-dev \
  libxtst-dev libxkbcommon-dev libwayland-dev wayland-protocols libdecor-0-dev \
  libegl-dev libgl-dev libdrm-dev libgbm-dev libasound2-dev libpulse-dev libudev-dev libdbus-1-dev
```

This is the set the build was developed with, not a verified minimum: SDL3 skips a backend whose
headers are missing, and you need at least X11 or Wayland. Boost is not needed (the live binary does not link
it). Other distributions: install the equivalents. The Vulkan and OpenSSL libraries are located with
`pkg-config`; if that fails, pass `VULKAN_LIBS=...` and `CRYPTO_LIBS=...` to `make`. The Fedora and
Arch builds are untested.

```
git submodule update --init --recursive --depth 1   # if you cloned without --recursive
tools/fetch_deps.sh
make setup ROMS="/path/to/PCSA00015.zip /path/to/PCSA00015_patch.zip /path/to/PCSA00015_addc.zip"   # or a Vita3K data dir
make -j4
./build/w2048-recomp-live
```

`make setup` is the same import the Flatpak runs: it builds `src/importer` (`build/import/w2k48-import`, needs the
fetched submodule, a C++23 compiler, cmake, ninja and the OpenSSL headers), then `tools/setup_game.py` writes `build/game/eboot.elf`
and `build/game/data` and checks both against the shipped hash lists; ROMS takes the same inputs as `--game` above, and
`SETUP_GAME=dir` writes elsewhere. The inputs are only read.

About 17 minutes of compiling at `-j4` on 6 cores, plus the Vita3K libraries and the renderer
port; about 10 GB RAM peak.

## 5. Make targets

| Target | What |
|---|---|
| `make` | the recommended build: setup check, Vita3K externals, renderer port, live binary |
| `make headless` | the plain deterministic build without renderer or Vulkan: `build/w2048-recomp` |
| `make setup ROMS="<paths>"` | your game (zips, a Vita3K data directory, ...) -> `build/game/eboot.elf`, `build/game/data`, hash-checked |
| `make externals` / `make port` | only the Vita3K libraries / only the renderer port library |
| `make run` | run the translation until a block budget or a named stop reason |
| `make round ROUNDS=n` | survey run: find blocks the run was missing and lift them (developers) |
| `make test` | the runtime's own tests |
| `make clean` | remove the build outputs in `build/` (keeps `build/game/`, `build/flatpak/` and `cache/`) |
| `make clean-game` | remove `build/game/` |
| `make distclean` | remove all of `build/` (the imported game and the Flatpak state included) and `cache/` |

A change to the runtime only is a relink; a change to `src/runtime/guest.h` rebuilds the
lifted blocks. Run one full build at a time.

## 6. Troubleshooting

- **Out of memory / the machine freezes during the build.** The translation compiles in 24
  parallel-able units; each can need 0.5 GB or more and the peak at 4 jobs is about 10 GB. Use
  `make -j2` (or `JOBS=2`), close other programs, or add swap. Whether 8 GB is enough at `-j2` has
  not been tested.
- **Compile error "implicit declaration of function" with a new compiler.** gcc 14 and later
  make this an error. If you see it in a file under `src/`, it is a project bug; report it
  with the compiler version.
- **cmake cannot find `std.cc` / libstdc++ modules (cmake 4.x with clang 21).** Known with the
  Flatpak SDK; the Flatpak build works around it in `packaging/flatpak/w2048-toolchain.cmake`, which
  points `CMAKE_CXX_STDLIB_MODULES_JSON` at the real `/usr/lib/x86_64-linux-gnu` path. For a native
  build with the same cmake and clang, set the same variable.
- **`Unhandled access to 0xF8` / SIGTRAP at first start.** The built-in shaders were not found
  (`cache/shaders-builtin`). `make` copies them; in the Flatpak they are installed with the app.
  The runtime now checks for the directory at start and exits with `error: the built-in shaders are
  missing: expected <dir>/shaders-builtin/vulkan ...`; `W2048_LIVE_ASSETS=DIR` overrides the directory.
- **An older build used another app id.** Earlier builds used `io.github.w2k48.Recomp` and, briefly,
  `io.github.okrjofdqw716.w2k48-recomp`; the current id is `io.github.flukeflipflop.w2k48-recomp`. Remove an old one with
  `flatpak uninstall --user io.github.w2k48.Recomp` or `flatpak uninstall --user io.github.okrjofdqw716.w2k48-recomp`.
  Saves are kept (they live in `~/.local/share/w2k48-recomp/savedata`), but the shader cache under `~/.var/app/` is rebuilt.
- **Setup refuses the update.** The `eboot_origin.bin` hash does not match 01.04. Check you have
  the update zip, not the base game.
- **Black window or no Vulkan device.** Run `vulkaninfo`; install your GPU's Vulkan driver.
- **No sound.** Try `--audio-backend alsa|pulse|sdl`, or `--audio-device NAME`.
- **Linking fails on `libvulkan` or `libcrypto`.** Pass `VULKAN_LIBS=...` and `CRYPTO_LIBS=...` to `make`
  (see section 4).

## 7. Developer-only extras (not needed to play)

- The census (`data/census.csv`) was produced with headless Ghidra (`tools/analysis/ghidra/`);
  it is shipped, so you do not need Ghidra.
- `tools/nav.py` drives the live binary for tests and screenshots (`python3 tools/nav.py list`).
- `bash tests/opcode-fuzz/build.sh` builds the CPU-semantics fuzzer (see CONTRIBUTING.md).
- `make test` runs the runtime unit tests.
