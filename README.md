# w2k48-recomp

A static recompilation of **WipEout 2048** (PS Vita, `PCSA00015`, update 01.04) into a native
x86-64 Linux program.

>[!IMPORTANT]
>Not affiliated with, endorsed by or sponsored by Sony Interactive Entertainment or Sony Group.
>"WipEout" and "PlayStation" are trademarks of their owners; they are used here only to name the
>game this program is compatible with.

You supply your own copy of the game. At build time, on your machine, the game's ARM/Thumb code
is translated to C, compiled, and linked with this project's own runtime (which replaces the Vita
operating system and libraries) and a port of [Vita3K](https://github.com/Vita3K/Vita3K)'s
GXM/Vulkan renderer. The repository contains no game code, no game assets and no binaries.

## Author Disclaimer

I've developed this project with AI-assisted coding, probably closer to Vibe-Coding. I'm a software developer, 
but reverse-engineering, emulating, porting falls outside of my expertise. See [docs/MOTIVATION.md](docs/MOTIVATION.md) for more information.

## Why choose this over Vita3K?

This recomp's renderer *is* Vita3K's, so the graphics options (resolution scale, screen filters
including FXAA/FSR, anisotropic filtering) are the same as in Vita3K. The reasons to pick the recomp:

1. **Static recompilation is faster than dynamic translation.** The game's ARM code is translated
   to C and compiled ahead of time with gcc, so nothing is translated while you play, and the
   compiler optimises whole functions rather than one JIT block at a time.
2. **The renderer carries fixes that stock Vita3K does not have yet.** The Vita3K tree used here
   has a series of bug fixes and improvements found while getting this game right
   (`src/renderer/patches/`: texture cache, shader cache, PVRTC textures, buffer coherence, and more).
   Sending the generally useful ones back to Vita3K is in progress.
3. **The renderer runs on its own host thread.** The game logic and the GPU work no longer share
   one CPU core, which cuts the frame time noticeably (measured: median frame 13.4 -> 9.4 ms at
   120 Hz, [docs/notes/performance.md](docs/notes/performance.md), "Threads off vs on").

Other differences:

| | w2k48-recomp | Vita3K |
|---|---|---|
| Vita OS and libraries | a runtime written for this one game, including the audio engine (SceNgs, from Project Nativ) | a general HLE of the system, for every game |
| Frame rate | 60 fps by default (the game shipped at 30); `--target-fps 30/60/120` | 30 fps, 60 with the community patch |
| Ad-hoc multiplayer | works between instances (a full two-player race was played) | no reports found of it working for this game |
| Online play | `--online` with configurable server addresses (experimental) | online tiles greyed out (no network pass) |
| Packaging | a sandboxed Flatpak with no network access by default | a general emulator you install the game into |

The costs: one game, one version (01.04) and Linux x86-64 only, a long build on your own machine,
and far less testing than Vita3K has had.

## Status

- Supports version 1.04 with DLCs. This is not flexible since it's annoying to test.
- Single player (inc. HD & Fury campaigns) seems fully playable (still testing). Should reach 60fps on any gaming system built in the last 10 years, can also be set to 120 fps target.
- Rendering: resolution scale, anisotropic filtering and screen filters are options
  (`--res-scale`, `--aniso`, `--screen-filter`).
- Ad-hoc multiplayer works between instances: two instances played a full race in testing.
- Online play (the original servers) is **off by default** and **experimental**: lobbies and the start
  of a race were reached in testing against a patched private server, and it is not known whether the
  original servers still accept clients. See [docs/KNOWN_ISSUES.md](docs/KNOWN_ISSUES.md).
  See [PSHome-MultiServer](https://github.com/GitHubProUser67/PSHome-MultiServer)
- Not working or not done: see [docs/KNOWN_ISSUES.md](docs/KNOWN_ISSUES.md).

Platform: **Linux x86-64 only.** Windows is not currently supported (feel free to submit a PR). 
Arm64 is not not meant to be supported, translation would look very different.

## Requirements

- Linux x86-64 with a Vulkan driver (Mesa or the NVIDIA driver), glibc 2.38 or newer
  (Ubuntu 24.04, Fedora 39, current Arch, SteamOS 3).
- A legally obtained copy of the game (see "Supported game version" below).
- To build: about 12 GB of free RAM (at `-j4`; use fewer jobs with less), about 30 GB of free disk
  for a native build (`build/` alone was about 23 GB when measured) or about 25 GB for the Flatpak
  (see [BUILDING.md](BUILDING.md)), plus about 4 GB for the game files in `build/game/`, and about
  50 minutes (Flatpak, 3 jobs) or about 17 minutes of compiling plus the dependencies (native,
  4 jobs) on a 6-core machine.
- **[planned]** The first start will precompile shaders on your machine and show a progress bar.
  Not implemented yet; until then shaders compile as they are first used.

## Before you build: audit it

You are about to compile and run a large program that is built from your game files, with the
permissions of your user account. Please read it first. The runtime is plain C and C++ and is
laid out by subject (`src/runtime/`, `src/renderer/`, `tools/`). If you want help reading
it, an LLM assistant is good at questions like "what files does this open and where does it
write?" - paste the relevant files, not secrets. Everything that matters is checkable:

- **Files.** Checkout build: the game is read from `build/game/` in the checkout, the shader and
  pipeline caches are written to `cache/`, logs go to `build/logs/`. Flatpak: the game is inside
  the app (read-only), caches are under `~/.var/app/io.github.flukeflipflop.w2k48-recomp/cache/w2k48-recomp`
  and logs under `~/.var/app/io.github.flukeflipflop.w2k48-recomp/.local/state/w2k48-recomp/logs` (all
  from `src/runtime/paths.c`). Save games go to `~/.local/share/w2k48-recomp/savedata` in
  both; in the Flatpak that is the only host directory the app can see. `tools/setup_game.py`
  (run by `make setup`) reads the game archives you point it at and writes `build/game/`. See the
  permissions table in [SECURITY.md](SECURITY.md#flatpak-permissions). The paths were checked by
  running the installed Flatpak and listing what it created: only its own `~/.var/app/` directory and
  the save directory.
- **Network.** None by default. The build itself has one networked step: fetching the pinned
  third-party sources (see [BUILDING.md](BUILDING.md)). At run time the program opens sockets
  only when you pass `--online` (the original game servers, or an address you give with
  `--online-muis` / `--online-svo`) or when you use the game's ad-hoc multiplayer mode (UDP on
  your local network). In the Flatpak the network is off unless you grant it
  ([SECURITY.md](SECURITY.md#flatpak-permissions), [BUILDING.md](BUILDING.md#running-the-flatpak-and-passing-options)).
- **Input devices.** Keyboard and gamepads through SDL3. No microphone. The camera calls are
  stubs (they return nothing).
- **No telemetry, no auto-update, no downloads at run time.**
- **Build scripts.** `Makefile` and `tools/` run compilers, Python and shell. The only
  scripts that use the network are listed in BUILDING.md.

Releases are source-only git tags; there are no binaries to verify (see [SECURITY.md](SECURITY.md)).

The flatpak itself only requires a limited amount of permissions (optional to network for multiplayer):
```
io.github.flukeflipflop.w2k48-recomp permissions:
    ipc       fallback-x11       pulseaudio           wayland
    dri       input              file access [1]

    [1] xdg-data/w2k48-recomp/savedata:create
```

## Supported game version

Only **PCSA00015, update 01.04** (APP_VER 01.04) is supported. The shipped function census is
valid for that one executable, and the setup step refuses any other.

You need three archives from your own dump: the base game, the 01.04 update and the DLC. `python3 configure.py --game <paths>` (or `make setup ROMS="<paths>"` for a native build) points the build at them; it
reads them, recognising each by its PARAM.SFO, not its file name:

| What | sha256 |
|---|---|
| `eboot_origin.bin` inside the update (`PCSA00015_patch.zip`) | `f68bcfa1b9bfce6f3e8c2a13d7cb0d0f5da22c63e17a2e9694ac6ec72f661f14` |
| decrypted executable (`build/game/eboot.elf`, produced by setup) | `3a6d0ce276d5db48fab67385b23956498850ab9a909a43eee8afa84e13e496b6` |

The import checks the hash of the decrypted `eboot.elf` (pinned in `data/eboot.sha256`; `make` checks it again) and
every file of `build/game/data` (path, size and sha256, in `data/game-data.sha256`, hashes only): a wrong version, a missing
patch or DLC or a damaged file stops the build at its first step with a message.

Inputs accepted (`--game PATH...`, any order): the three zips (the base game supplies `PSP2/data.psarc`; the patch zip holds
`mai_moe/eboot_origin.bin` - the "Mai" patch layout - plus `PSP2/data1.psarc` and `data2.psarc`; the DLC zip supplies the HD and
Fury packs; the DLC is required); a Vita3K data directory (its `ux0/app/PCSA00015`, `ux0/patch/PCSA00015` and
`ux0/addcont/PCSA00015`); a directory of zips; a directory with `eboot.elf` and `data/`. `.pkg` files are not supported (see "Why not .pkg" below).

### Why not .pkg

`.pkg` files (the Store/NoPSN package format) are not supported. Reading one means decrypting its container and installing it the way Vita3K
does, with Vita3K's package code, which depends on the emulator's virtual file system and its whole environment; the import
tool here is built from a few standalone Vita3K sources only. The supported inputs are the plain forms: the zips of the base game, the 01.04
update and the DLC (as Vita3K's installer takes them), a Vita3K data directory (install the `.pkg` files with Vita3K first and pass its
`ux0` data), or a directory with `eboot.elf` and `data/`.

Where to get the game is up to you. This project does not help with piracy and will not answer
questions about it.

## Quick start (Flatpak, recommended)

The Flatpak builds on your machine from your game files, then runs sandboxed.

Get the source with `git clone --recursive`, not from a release zip or tar.gz: GitHub's "Source code" archives leave the
`third_party/Vita3K` submodule empty and carry no `.git`, so they will not build. After a plain clone, run
`git submodule update --init --recursive`.

```
git clone --recursive --shallow-submodules https://github.com/FlukeFlipFlop/w2k48-recomp
cd w2k48-recomp
python3 configure.py --game /path/to/your/PCSA00015*.zip   # checks flatpak, fetches the submodules and FFmpeg (the only network
                                                         # step), writes build/flatpak/build.sh; --game takes zips or a Vita3K data dir
bash build/flatpak/build.sh   # offline, validates your game first, ~50 min, writes dist/w2k48-recomp.flatpak
flatpak install --user dist/w2k48-recomp.flatpak
flatpak run io.github.flukeflipflop.w2k48-recomp --res-scale 2 --aniso 16 --screen-filter FXAA # better looking graphics, you can also set --target-fps 120.
```

Details, the native build and troubleshooting: [BUILDING.md](BUILDING.md).

The bundle contains your game files: it is personal, never share it. The app has GPU, display,
audio and gamepad access, and read-write access to the save directory only. It has no network
access. To enable online play:
`flatpak override --user --share=network io.github.flukeflipflop.w2k48-recomp` and start with `--online`.
Passing options, saves and settings: [BUILDING.md](BUILDING.md#running-the-flatpak-and-passing-options).
Every permission and what it also allows: [SECURITY.md](SECURITY.md#flatpak-permissions).

## Layout

| Path | What |
|---|---|
| `src/runtime/` | the HLE runtime: the Vita system calls, threads, memory, audio, video, networking |
| `src/recompiler/` | the translator: the walker (`walker/`) and the emitters, ARM to C via dynarmic's A32 frontend |
| `src/overlays/`, `src/importer/` | hand-written semantic overlays; the game-import tool (`w2k48-import`) |
| `src/renderer/` | the port of Vita3K's GXM renderer, and the patch series carried against Vita3K |
| `data/` | shipped inputs: function census, import table, extra block roots, executable and data hashes; `data/callgraph/` |
| `third_party/` | `Vita3K` (upstream, a pinned submodule) and the vendored libatrac9 and HEVAG tables |
| `tests/` | the opcode fuzzer (`tests/opcode-fuzz`); the runtime's unit tests are in `src/runtime/tests` |
| `tools/` | setup, analysis, benchmarks, the navigation test harness (`nav.py`) |
| `build/` | every temporary file (native build, `build/game`, Flatpak state); `python3 configure.py --clean` removes it |
| `docs/` | `DOCUMENTATION.md`, `DECISIONS.md`, `KNOWN_ISSUES.md`, `MOTIVATION.md`; `docs/notes/` is one file per subject, indexed in `docs/notes/README.md` |

[docs/DOCUMENTATION.md](docs/DOCUMENTATION.md) explains the pipeline end to end.

## Contributing, security, licence

[CONTRIBUTING.md](CONTRIBUTING.md), [SECURITY.md](SECURITY.md),
[docs/KNOWN_ISSUES.md](docs/KNOWN_ISSUES.md), [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

Licence: **GPL-3.0-or-later** (see `LICENSE`). The project derives from Vita3K and Project Nativ
(both GPL-2.0-or-later) and links components under the Apache-2.0 licence; GPLv3 is the licence
under which all of that combines. No game code or data is included in this repository, and the
program you build from your own game files must not be redistributed.

## Credits

- **[Vita3K](https://github.com/Vita3K/Vita3K)** - the renderer, shader translator and the
  behavioural reference for the Vita system. This project is built on its work and carries a
  patch series against it; we try to upstream what is generally useful.
- **[Project Nativ](https://github.com/TheLostPantheon/nativ)** - the audio engine (SceNgs)
  port in `src/runtime/ngs.c`.
- **[dynarmic](https://github.com/merryhime/dynarmic)** (and the Vita3K fork) - the ARM decoder
  and IR used by the translator.
- **[LibAtrac9](https://github.com/Thealexbarney/LibAtrac9)** (Alex Barney) - ATRAC9 decoding.
- **[vgmstream](https://github.com/vgmstream/vgmstream)** - the HE-VAG coefficient table.
- **vitasdk / vita-headers** and the PSDevWiki community for public documentation of the platform.
- Everyone listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
